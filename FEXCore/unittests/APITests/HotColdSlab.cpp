// SPDX-License-Identifier: MIT
// jdrly/gw2-on-mac#745: FEX_HOTCOLDSLAB. Where the units go in a code buffer, and that a unit whose hot and cold code are
// apart runs, and resolves a host PC, as one in a single piece does.
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "TestContext.h"

#include "Interface/Context/Context.h"
#include "Interface/Core/CPUBackend.h"
#include "Interface/Core/HotColdSlab.h"
#include "Interface/Core/LookupCache.h"
#include "../../../Source/Windows/Common/SuspendRelocator.h"

#include <FEXCore/Config/Config.h>
#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Core/HostFeatures.h>
#include <FEXCore/Core/X86Enums.h>
#include <FEXCore/Debug/InternalThreadState.h>
#include <FEXCore/Utils/ArchHelpers/Arm64.h>
#include <FEXCore/Utils/TypeDefines.h>

#include <aarch64/instructions-aarch64.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <functional>
#include <initializer_list>
#include <mutex>
#include <optional>
#include <random>
#include <set>
#include <sys/mman.h>
#include <thread>
#include <utility>
#include <vector>

namespace {
using namespace FEXCore;
using namespace FEXCore::Config;
using CPU::HotColdSlab;
using BlockLayout = CPU::CPUBackend::BlockLayout;
using SuspendBlockInfo = Context::Context::SuspendBlockInfo;

constexpr uint32_t ARENA = HotColdSlab::ArenaSize;
constexpr uint32_t HEADER_WORDS = sizeof(CPU::CPUBackend::JITCodeHeader) / sizeof(uint32_t);

// A code buffer with units that are filled with a tag instead of code
class UnitBuffer final {
public:
  struct Unit {
    uint8_t* Hot;
    uint32_t HotSize;
    uint8_t* Cold;
    uint32_t ColdSize;
    uint32_t Tag;
  };

  explicit UnitBuffer(size_t Size)
    : Buffer {Size, false, true} {}

  // As EmitJITCode does it
  std::optional<Unit> Add(uint32_t HotSize, uint32_t ColdSize, uint32_t Tag = 0) {
    constexpr uint32_t METADATA = sizeof(HotColdSlab::Unit) + 48;
    const auto Allocated = Buffer.Slab->Allocate(HotSize, ColdSize, METADATA);
    if (!Allocated) {
      return std::nullopt;
    }
    std::fill_n(reinterpret_cast<uint32_t*>(Allocated->Hot), HotSize / 4, Tag);
    std::fill_n(reinterpret_cast<uint32_t*>(Allocated->Cold), ColdSize / 4, Tag);
    const HotColdSlab::Unit Unit {HotSize, static_cast<uint32_t>(Offset(Allocated->Cold)), ColdSize, METADATA};
    memcpy(Allocated->Metadata, &Unit, sizeof(Unit));
    const uint32_t ToTail = Allocated->Metadata + sizeof(Unit) - Buffer.Slab->GetMetadataBase();
    memcpy(Allocated->Hot, &ToTail, sizeof(ToTail));
    Buffer.RegisterBlock(Allocated->Hot);
    return {{Allocated->Hot, HotSize, Allocated->Cold, ColdSize, Tag}};
  }

  ptrdiff_t Offset(const uint8_t* Address) const {
    return Address - Buffer.GetBufferBase();
  }

  // Whether the first and last bytes of both parts are found as this unit's
  bool Finds(const Unit& Unit) {
    return std::ranges::all_of(std::array {Unit.Hot, Unit.Hot + Unit.HotSize - 1, Unit.Cold, Unit.Cold + Unit.ColdSize - 1},
                               [&](const uint8_t* Address) { return Buffer.FindBlock(reinterpret_cast<uintptr_t>(Address)) == Unit.Hot; });
  }

  CPU::CodeBuffer Buffer;
};

constexpr uint32_t THREADS = 8;

// Calls Work with the index of each of eight threads, which start it at the same time
void InThreads(const std::function<void(uint32_t)>& Work) {
  std::atomic<uint32_t> Ready {};
  std::vector<std::thread> Threads;
  for (uint32_t Index = 0; Index < THREADS; ++Index) {
    Threads.emplace_back([&, Index] {
      ++Ready;
      while (Ready != THREADS) {}
      Work(Index);
    });
  }
  for (auto& Thread : Threads) {
    Thread.join();
  }
}

using Options = std::vector<std::pair<ConfigOption, const char*>>;
const Options OFF {};
const Options ON {{CONFIG_HOTCOLDSLAB, "1"}};

// The guest's memory. It has the same address in every test, so that what two guests leave can be compared.
constexpr uint64_t BASE = 0x2'0000'0000;
constexpr uint64_t MAPPED_SIZE = 0x40000;
// A row of FXSAVEs, each about 500 bytes of host code, then a jp over 100 more of them, and MAIN. From LARGE, all that is
// more than an arena, and from SPREAD the tbz of the jp can't reach MAIN. FEX makes a second unit from about 3000 on.
constexpr uint64_t LARGE = BASE;
constexpr uint64_t SPREAD = LARGE + 2400 * 3;
// MAIN has every kind of reference between the blocks of a unit and the code behind them: a multiplication whose operand
// isn't exact in 32 bits, a call, an indirect call, guest addresses and a return
constexpr uint64_t MAIN = SPREAD + 6 + 100 * 3;
constexpr uint64_t LEAF = MAIN + 0x100;
constexpr uint64_t OTHER = MAIN + 0x140;
constexpr uint64_t MMX = MAIN + 0x180;
constexpr uint64_t CALLBACK_RETURN = MAIN + 0x1C0;
constexpr uint64_t LOAD = MAIN + 0x1E0;
constexpr uint64_t DATA = BASE + 0x20000;
constexpr uint64_t STACK = BASE + 0x30000;

// One at a time
class Guest final {
public:
  explicit Guest(const Options& Set) {
    void* const Memory =
      mmap(reinterpret_cast<void*>(BASE), MAPPED_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    REQUIRE(Memory == reinterpret_cast<void*>(BASE));
    Put(MAIN, {0x48, 0xFF, 0xC0,                         // 00: inc rax
               0xD9, 0x01,                               // 03: fld dword [rcx]
               0xDC, 0x0A,                               // 05: fmul qword [rdx]
               0xD9, 0x19,                               // 07: fstp dword [rcx]
               0xFF, 0xCE,                               // 09: dec esi
               0x75, 0xF3,                               // 0b: jne 00
               0xE8, 0xEE, 0x00, 0x00, 0x00,             // 0d: call LEAF
               0x41, 0xFF, 0xD0,                         // 12: call r8
               0x48, 0x8D, 0x1D, 0x00, 0x00, 0x00, 0x00, // 15: lea rbx, [rip]
               0xC3});                                   // 1c: ret
    Put(LEAF, {0x48, 0x83, 0xC0, 0x10, 0xC3});           // add rax, 0x10; ret
    Put(OTHER, {0x48, 0x8D, 0x40, 0x20, 0xC3});          // lea rax, [rax + 0x20]; ret
    Put(MMX, {0x0F, 0x6F, 0x01,                          // movq mm0, [rcx]
              0x0F, 0xFC, 0x02,                          // paddb mm0, [rdx]
              0x0F, 0x6F, 0x0A,                          // movq mm1, [rdx]
              0x0F, 0x7F, 0x01,                          // movq [rcx], mm0
              0x0F, 0x77, 0xC3});                        // emms; ret
    Put(CALLBACK_RETURN, {0x0F, 0x3E});                  // FEX's CALLBACKRET
    Put(LOAD, {0x8B, 0x01, 0xC3});                       // mov eax, [rcx]; ret
    for (uint64_t Address = LARGE; Address < MAIN; Address += 3) {
      Put(Address, {0x0F, 0xAE, 0x01}); // fxsave [rcx]
    }
    Put(SPREAD, {0x0F, 0x8A, 0x2C, 0x01, 0x00, 0x00}); // jp MAIN

    Initialize();
    FEXCore::Config::Set(CONFIG_IS64BIT_MODE, "1");
    FEXCore::Config::Set(CONFIG_MULTIBLOCK, "1");
    FEXCore::Config::Set(CONFIG_MAXINST, "10000");
    FEXCore::Config::Set(CONFIG_RETURNLOOKUPOUTOFLINE, "1");
    FEXCore::Config::Set(CONFIG_INDIRECTCALLCACHE, "1");
    FEXCore::Config::Set(CONFIG_GUESTADDRESSLITERALS, "1");
    FEXCore::Config::Set(CONFIG_X87REDUCEDPRECISION, "1");
    FEXCore::Config::Set(CONFIG_SUSPENDWITHOUTPOLL, "1");
    EnableSimulatorRuntimeCalls();
    for (const auto& [Option, Value] : Set) {
      FEXCore::Config::Set(Option, Value);
    }

    FEXCore::HostFeatures Features {};
    Features.DCacheLineLog2 = 6;
    Features.SupportsAtomics = true;
    Features.ProcessFeatures.Is64BitMode = true;
    CTX = Context::Context::CreateNewContext(Features);
    CTX->SetSyscallHandler(&Syscall);
    CTX->SetSignalDelegator(&Signal);
    CTX->SetSuspendWithoutPollActive(true);
    REQUIRE(CTX->InitCore());
    Thread = CTX->CreateThread(nullptr);
    REQUIRE(Thread != nullptr);
    Init64BitGDT(State(), Gdt);
    Thread->CallRetStackBase = mmap(nullptr, CALLRET_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    REQUIRE(Thread->CallRetStackBase != MAP_FAILED);
    Thread->CurrentFrame->Pointers.ThunkCallbackRet = CALLBACK_RETURN;
  }

  ~Guest() {
    void* const CallRetStack = Thread->CallRetStackBase;
    CTX->DestroyThread(Thread);
    CTX.reset();
    Shutdown();
    munmap(CallRetStack, CALLRET_SIZE);
    munmap(reinterpret_cast<void*>(BASE), MAPPED_SIZE);
  }

  Core::CPUState& State() {
    return Thread->CurrentFrame->State;
  }
  HotColdSlab* Slab() {
    return static_cast<Context::ContextImpl*>(CTX.get())->GetLatest()->Slab.get();
  }

  uint64_t Compile(uint64_t Function) {
    const uint64_t HostEntry = static_cast<Context::ContextImpl*>(CTX.get())->CompileBlock(Thread->CurrentFrame, Function, 0);
    REQUIRE(HostEntry != 0);
    return HostEntry;
  }
  // As if the guest had written to its code
  void DropCode() {
    std::scoped_lock Lock(CTX->GetCodeInvalidationMutex());
    CTX->InvalidateCodeBuffersCodeRange(BASE, DATA - BASE);
    CTX->InvalidateThreadCachedCodeRange(Thread, BASE, DATA - BASE);
  }

  // The unit that has HostPC
  BlockLayout Layout(uint64_t HostPC) const {
    return Thread->CPUBackend->GetBlockLayout(Thread->CPUBackend->FindBlockHeader(HostPC));
  }
  SuspendBlockInfo SuspendInfo(uint64_t HostPC) const {
    SuspendBlockInfo Info;
    REQUIRE(CTX->LookupSuspendBlockInfo(Thread, HostPC, Info));
    return Info;
  }

  // The registers and memory that Function leaves
  std::vector<uint64_t> Run(uint64_t Function) {
    std::ranges::fill(State().gregs, 0);
    State().gregs[X86State::REG_RCX] = DATA;
    State().gregs[X86State::REG_RDX] = DATA + 0x300;
    State().gregs[X86State::REG_RSI] = 3;
    State().gregs[X86State::REG_RSP] = STACK;
    State().gregs[X86State::REG_R8] = OTHER;
    State().callret_sp = reinterpret_cast<uint64_t>(Thread->CallRetStackBase) + CALLRET_SIZE / 4;
    State().FCW = 0x7F; // 24-bit precision
    constexpr float Value = 1.5f;
    constexpr double Factor = 1.0 + 0x1p-40;
    memset(reinterpret_cast<void*>(DATA), 0, 0x400);
    memcpy(reinterpret_cast<void*>(DATA), &Value, sizeof(Value));
    memcpy(reinterpret_cast<void*>(DATA + 0x300), &Factor, sizeof(Factor));
    CTX->HandleCallback(Thread, Function);

    std::vector<uint64_t> Left(std::begin(State().gregs), std::end(State().gregs));
    const auto* const Data = reinterpret_cast<const uint64_t*>(DATA);
    Left.insert(Left.end(), Data, Data + 0x400 / sizeof(uint64_t));
    return Left;
  }

  fextl::unique_ptr<Context::Context> CTX;
  Core::InternalThreadState* Thread {};

private:
  static constexpr auto CALLRET_SIZE = Core::InternalThreadState::CALLRET_STACK_SIZE;

  void Put(uint64_t Address, std::initializer_list<uint8_t> Code) {
    memcpy(reinterpret_cast<void*>(Address), Code.begin(), Code.size());
  }

  DummySyscallHandler Syscall;
  DummySignalDelegator Signal;
  Core::CPUState::gdt_segment Gdt[32] {};
};

// A word of a unit. An instruction that refers to a place in the unit has that place's offset instead of an immediate.
struct Word {
  uint32_t Inst;
  std::optional<uint64_t> Target;
  bool operator==(const Word&) const = default;
};

std::vector<Word> Decode(const BlockLayout& Block) {
  std::vector<Word> Words;
  for (uint64_t Offset = 0; Offset < Block.CodeSize; Offset += sizeof(uint32_t)) {
    const auto* const Inst = reinterpret_cast<const vixl::aarch64::Instruction*>(Block.AddressOf(Offset));
    const void* Target {};
    if (Inst->IsLoadLiteral()) {
      Target = Inst->GetLiteralAddress<const void*>();
    } else if (Inst->IsPCRelAddressing() || Inst->IsImmBranch()) {
      Target = Inst->GetImmPCOffsetTarget();
    }

    auto& Word = Words.emplace_back(static_cast<uint32_t>(Inst->GetInstructionBits()));
    if (Target && Block.OffsetOf(reinterpret_cast<uint64_t>(Target))) {
      Word.Target = Block.OffsetOf(reinterpret_cast<uint64_t>(Target));
      Word.Inst &= Inst->IsUncondBranchImm() ? 0xFC00'0000 : 0xFF00'001F;
    }
  }
  return Words;
}

int64_t Read64(const std::vector<Word>& Words, size_t Index) {
  return static_cast<int64_t>(uint64_t {Words[Index + 1].Inst} << 32 | Words[Index].Inst);
}

// What FEX makes of the host PCs of a unit, each thing once until it changes
struct Place {
  uint64_t RIP;
  uint64_t SafePoint;
  std::array<uint64_t, 16> MM;
  uint8_t ValidMask, Top;
  bool operator==(const Place&) const = default;
};

std::vector<Place> Resolve(Guest& G, uint64_t Function) {
  // A value at each place that the unit can keep one of the guest's registers in
  alignas(16) std::array<__uint128_t, 32> Registers;
  alignas(16) std::array<__uint128_t, 64> Spilled;
  for (size_t i = 0; i < Registers.size(); ++i) {
    Registers[i] = 0x100 + i;
  }
  for (size_t i = 0; i < Spilled.size(); ++i) {
    Spilled[i] = 0x200 + i;
  }

  const auto HostEntry = G.Compile(Function);
  const auto Block = G.Layout(HostEntry);
  const auto Unit = G.SuspendInfo(HostEntry);
  auto& State = G.State();
  std::vector<Place> Places;
  for (uint64_t Offset = *Block.OffsetOf(Unit.CodeBegin); Offset <= *Block.OffsetOf(Unit.CodeOnlyEnd - 4); Offset += 4) {
    const uint64_t PC = Block.AddressOf(Offset);
    Place Place {.RIP = G.CTX->RestoreRIPFromHostPC(G.Thread, PC)};
    const auto Info = G.SuspendInfo(PC);
    Place.SafePoint = Info.IsAtSafePoint ? Info.SafePointRIP : 0;
    REQUIRE(Info.SafePoints == Unit.SafePoints);

    memset(State.mm, 0, sizeof(State.mm));
    State.AbridgedFTW = 0;
    State.flags[X86State::X87FLAG_TOP_LOC] = 0;
    G.CTX->ReconstructPendingVectors(G.Thread, PC, Registers.data(), reinterpret_cast<uint64_t>(Spilled.data()));
    G.CTX->ReconstructX87State(G.Thread, PC, Registers.data(), reinterpret_cast<uint64_t>(Spilled.data()));
    memcpy(Place.MM.data(), State.mm, sizeof(Place.MM));
    Place.ValidMask = State.AbridgedFTW;
    Place.Top = State.flags[X86State::X87FLAG_TOP_LOC];
    if (Places.empty() || Places.back() != Place) {
      Places.push_back(Place);
    }
  }
  return Places;
}
} // namespace

TEST_CASE("HotColdSlab - hot and cold code meet in an arena, and the last one ends before the guard page") {
  UnitBuffer Units {16 * 1024 * 1024};
  const size_t Usable = Units.Buffer.UsableSize();
  std::vector<UnitBuffer::Unit> Added;
  while (const auto Unit = Units.Add(0x300, 0x100)) {
    Added.push_back(*Unit);
  }

  // All but the last arena are filled to the byte
  const size_t PerArena = ARENA / 0x400;
  REQUIRE(Added.size() == 15 * PerArena + (ARENA - (16 * ARENA - Usable)) / 0x400);
  for (size_t i = 0; i < Added.size(); ++i) {
    const size_t Arena = i / PerArena * ARENA;
    REQUIRE(Units.Offset(Added[i].Hot) == Arena + i % PerArena * 0x300);
    REQUIRE(Units.Offset(Added[i].Cold) == std::min(Arena + ARENA, Usable) - (i % PerArena + 1) * 0x100);
    REQUIRE(Units.Finds(Added[i]));
  }
  CHECK(Added[PerArena - 1].Hot + 0x300 == Added[PerArena - 1].Cold);
  CHECK(Units.Offset(Added[15 * PerArena].Cold) + 0x100 == Usable);
  CHECK(CatchFault([&] { *const_cast<volatile uint8_t*>(Units.Buffer.GetBufferBase() + Usable) = 0; }));
}

TEST_CASE("HotColdSlab - a unit larger than an arena has its cold code right behind its hot code") {
  UnitBuffer Units {16 * 1024 * 1024};
  const auto First = Units.Add(0x100, 0x200);
  const auto Large = Units.Add(ARENA, 0x10);
  const auto Largest = Units.Add(ARENA + 0x100, 2 * ARENA);
  const auto Full = Units.Add(ARENA - 0x100, 0x100);
  REQUIRE((First && Large && Largest && Full));
  CHECK(Units.Offset(First->Hot) == 0);
  CHECK(Units.Offset(First->Cold) == ARENA - 0x200);
  CHECK(Units.Offset(Large->Hot) == ARENA);
  CHECK(Large->Cold == Large->Hot + ARENA);
  // It never begins in the active arena, here the one after the previous unit
  CHECK(Units.Offset(Largest->Hot) == 4 * ARENA);
  CHECK(Largest->Cold == Largest->Hot + ARENA + 0x100);
  CHECK(Units.Offset(Full->Hot) == 8 * ARENA);
  CHECK(Units.Offset(Full->Cold) == 9 * ARENA - 0x100);
  for (const auto& Unit : {*First, *Large, *Largest, *Full}) {
    CHECK(Units.Finds(Unit));
  }
  // Nothing is between the two parts of the first, or behind the large one
  CHECK(!Units.Buffer.FindBlock(reinterpret_cast<uintptr_t>(First->Hot + 0x100)));
  CHECK(!Units.Buffer.FindBlock(reinterpret_cast<uintptr_t>(Large->Cold + 0x10)));

  // One that doesn't fit anymore leaves the rest to others
  CHECK(!Units.Add(8 * ARENA, 0x10));
  CHECK(Units.Add(0x100, 0x100));
}

TEST_CASE("HotColdSlab - eight threads allocate at once") {
  UnitBuffer Units {64 * 1024 * 1024};
  std::array<std::vector<UnitBuffer::Unit>, THREADS> Added;
  std::atomic<size_t> NotFound {};
  InThreads([&](uint32_t Index) {
    std::minstd_rand Random {Index + 1};
    const auto Size = [&](uint32_t Max) {
      return (Random() % (Max / 16) + 1) * 16;
    };
    for (uint32_t i = 0;; ++i) {
      const bool IsLarge = i == 100;
      const auto Unit = Units.Add(IsLarge ? ARENA + 0x100 : Size(0x2000), Size(0x800), Index << 24 | i);
      if (!Unit) {
        break;
      }
      NotFound += !Units.Finds(*Unit);
      Added[Index].push_back(*Unit);
    }
  });
  CHECK(NotFound == 0);
  for (const auto& Own : Added) {
    for (const auto& Unit : Own) {
      // Another unit in the same place would have left its tag
      const auto* const Hot = reinterpret_cast<const uint32_t*>(Unit.Hot);
      const auto* const Cold = reinterpret_cast<const uint32_t*>(Unit.Cold);
      REQUIRE(std::all_of(Hot + HEADER_WORDS, Hot + Unit.HotSize / 4, [&](uint32_t Word) { return Word == Unit.Tag; }));
      REQUIRE(std::all_of(Cold, Cold + Unit.ColdSize / 4, [&](uint32_t Word) { return Word == Unit.Tag; }));
      REQUIRE(Units.Finds(Unit));
    }
  }

  // No arena is left before it is full
  CPU::CodeBuffer Filled {64 * 1024 * 1024, false, true};
  std::atomic<size_t> Count {};
  InThreads([&](uint32_t) {
    size_t Own = 0;
    while (Filled.Slab->Allocate(16, 16, 16)) {
      ++Own;
    }
    Count += Own;
  });
  CHECK(Count == Filled.UsableSize() / 32);
}

TEST_CASE("HotColdSlab - a unit's references hold whether its parts are an arena apart or next to each other") {
  // SPREAD has far jumps, and with them neither literals of guest addresses nor an indirect call cache
  const uint64_t Function = GENERATE(MAIN, SPREAD);
  Guest G {ON};
  const auto Far = G.Layout(G.Compile(Function));
  REQUIRE(Far.ColdBegin + Far.ColdSize == Far.Begin + ARENA);
  const auto FarWords = Decode(Far);

  // Made again, it gets all that is left of the arena
  G.DropCode();
  REQUIRE(G.Slab()->Allocate(ARENA - 2 * Far.CodeSize, 0, 16));
  const auto Near = G.Layout(G.Compile(Function));
  REQUIRE(Near.ColdBegin == Near.Begin + Near.HotSize);
  REQUIRE(Near.Begin + Near.CodeSize == Far.ColdBegin);
  const auto NearWords = Decode(Near);
  REQUIRE(NearWords.size() == FarWords.size());

  std::set<uint32_t> ToCold, ToHot;
  for (size_t i = HEADER_WORDS; i < NearWords.size(); ++i) {
    if (const auto& [Inst, Target] = NearWords[i]; Target && (i * 4 < Near.HotSize) != (*Target < Near.HotSize)) {
      (*Target < Near.HotSize ? ToHot : ToCold).insert(Inst & 0xFF00'0000);
    }
  }
  if (Function == MAIN) {
    CHECK(ToCold == std::set<uint32_t> {0x5800'0000, 0x9400'0000, 0xB400'0000, 0xB500'0000}); // ldr, bl, cbz, cbnz
    CHECK(ToHot == std::set<uint32_t> {0x1000'0000, 0x1400'0000});                            // adr, b
  } else {
    CHECK(ToCold == std::set<uint32_t> {0x1400'0000, 0x9400'0000}); // b, bl
    CHECK(ToHot == std::set<uint32_t> {0x1400'0000});
  }

  // All else that differs is how far each thunk is from its call
  const int64_t Distance = Far.ColdBegin - (Far.Begin + Far.HotSize);
  size_t CallerOffsets {};
  for (size_t i = HEADER_WORDS; i < NearWords.size(); ++i) {
    if (NearWords[i] != FarWords[i]) {
      CAPTURE(i * 4, Near.HotSize);
      REQUIRE(i % 2 == 0);
      REQUIRE(Read64(FarWords, i) == Read64(NearWords, i) - Distance);
      ++CallerOffsets;
    }
  }
  CHECK(CallerOffsets == (Function == MAIN ? 2 : 1));
}

TEST_CASE("HotColdSlab - host PCs in hot and cold code resolve as in a unit in one piece") {
  const uint64_t Function = GENERATE(MAIN, MMX);
  const auto InOnePiece = [&] {
    Guest G {OFF};
    return Resolve(G, Function);
  }();
  CHECK(InOnePiece.size() > 5);
  CHECK(std::ranges::any_of(InOnePiece,
                            [](const Place& Place) { return std::ranges::any_of(Place.MM, [](uint64_t Value) { return Value != 0; }); }));

  Guest G {ON};
  CHECK(Resolve(G, Function) == InOnePiece);

  const auto Block = G.Layout(G.Compile(Function));
  for (uint64_t Offset = 0; Offset < Block.CodeSize; Offset += 4) {
    REQUIRE(G.Layout(Block.AddressOf(Offset)).Tail == Block.Tail);
  }
  CHECK(!G.Thread->CPUBackend->FindBlockHeader(Block.Begin + Block.HotSize));
  // HandleUnalignedAccess takes this lock
  CHECK(!G.Thread->CPUBackend->IsAddressInCodeBuffer(reinterpret_cast<uint64_t>(&Block.Tail->SpinLockFutex)));
  CHECK(Block.Tail->SpinLockFutex == 0);
}

TEST_CASE("HotColdSlab - the window of a suspended thread stays in its part of the unit") {
  using namespace FEX::Windows::SuspendRelocator;
  Guest G {ON};
  const auto HostEntry = G.Compile(MAIN);
  const auto Block = G.Layout(HostEntry);
  const auto Unit = G.SuspendInfo(HostEntry);
  REQUIRE(Unit.OutOfLineBegin == Block.ColdBegin);
  REQUIRE(Unit.SubblocksEnd < Unit.OutOfLineBegin);
  REQUIRE(Unit.OutOfLineBegin < Unit.JumpThunksBegin);
  REQUIRE(Unit.JumpThunksBegin < Unit.CodeOnlyEnd);

  const auto Check = [&](uint64_t PC, uint64_t PartBegin, uint64_t PartEnd) {
    CAPTURE(PC - Block.Begin);
    const auto Region = FindRegion(PC, G.SuspendInfo(PC));
    uint64_t Begin {}, End {};
    REQUIRE(ComputeWindow(PC, Region.Begin, Region.End, Unit.SafePoints, Begin, End));
    REQUIRE(Begin >= PartBegin);
    REQUIRE(End <= PartEnd);
  };
  for (uint64_t PC = Unit.CodeBegin; PC < Unit.SubblocksEnd; PC += 4) {
    Check(PC, Unit.CodeBegin, Unit.SubblocksEnd);
  }
  for (uint64_t PC = Unit.OutOfLineBegin; PC < Unit.JumpThunksBegin; PC += 4) {
    Check(PC, Unit.OutOfLineBegin, Unit.JumpThunksBegin);
  }
  for (uint64_t PC = Unit.JumpThunksBegin; PC < Unit.CodeOnlyEnd; PC += 4) {
    Check(PC, Unit.JumpThunksBegin, Unit.CodeOnlyEnd);
  }
}

TEST_CASE("HotColdSlab - guest code leaves what it does without it") {
  const auto Results = [](const Options& Set) {
    Guest G {Set};
    std::vector<std::vector<uint64_t>> Left;
    const auto Run = [&](uint64_t Function) {
      // The second run arms the indirect call and links the calls, and the third goes straight to what they call
      for (size_t i = 0; i < 3; ++i) {
        Left.push_back(G.Run(Function));
      }
      const auto Block = G.Layout(G.Compile(Function));
      const auto Calls = [&](uint64_t Callee) {
        const auto HostEntry = reinterpret_cast<const vixl::aarch64::Instruction*>(G.Compile(Callee));
        for (uint64_t Offset = 0; Offset < Block.CodeSize; Offset += 4) {
          const auto* const Inst = reinterpret_cast<const vixl::aarch64::Instruction*>(Block.AddressOf(Offset));
          if (Inst->IsUncondBranchImm() && Inst->GetImmPCOffsetTarget() == HostEntry) {
            return true;
          }
        }
        return false;
      };
      CHECK(Calls(LEAF));
      // A unit with far jumps has no indirect call cache
      CHECK(Calls(OTHER) == (Function == MAIN));
      return Block;
    };

    Run(MAIN);
    G.CTX->ClearCodeCache(G.Thread);
    Run(MAIN);

    Run(SPREAD);
    const auto Large = Run(LARGE);
    CHECK(Large.CodeSize > ARENA);
    if (G.Slab()) {
      CHECK(Large.ColdBegin == Large.Begin + Large.HotSize);
      // With no room left, the unit goes to a new code buffer. The callback that fills that keeps the one it interrupted.
      const auto Old = G.Layout(G.Compile(MAIN));
      auto* const Full = G.Slab();
      while (Full->Allocate(ARENA, 0, 16)) {}
      G.DropCode();
      Run(MAIN);
      CHECK(G.Slab() != Full);
      CHECK(G.Layout(Old.ColdBegin).Tail == Old.Tail);
    } else {
      Run(MAIN);
    }
    return Left;
  };
  const auto InOnePiece = Results(OFF);
  CHECK(InOnePiece[0][X86State::REG_RAX] == 3 + 0x10 + 0x20);
  CHECK(Results(ON) == InOnePiece);
}

TEST_CASE("HotColdSlab - off by default, and where a unit has to be in one piece") {
  CHECK(!Guest {OFF}.Slab());
  CHECK(Guest {ON}.Slab());
  // LookupCache.cpp has the disk cache
  CHECK(!Guest {{{CONFIG_HOTCOLDSLAB, "1"}, {CONFIG_ENTRYHEADERLOOKUP, "0"}}}.Slab());
  CHECK(!Guest {{{CONFIG_HOTCOLDSLAB, "1"}, {CONFIG_ENABLECODECACHINGWIP, "1"}}}.Slab());
}

#ifdef __aarch64__
TEST_CASE("HotColdSlab - an unaligned load in hot or cold code is patched with the lock in the metadata held") {
  Guest G {ON};
  const auto Block = G.Layout(G.Compile(LOAD));
  auto* const Hot = reinterpret_cast<uint32_t*>(Block.Begin);
  auto* const HotEnd = Hot + Block.HotSize / 4;
  auto* const Load = std::find_if(Hot, HotEnd, [](uint32_t Inst) { return (Inst & 0x3FFF'FC00) == 0x08DF'FC00; }); // ldar
  REQUIRE(Load != HotEnd);
  // FEX puts no guest access in cold code
  auto* const Copy = reinterpret_cast<uint32_t*>(Block.ColdBegin);
  std::copy_n(Load, 2, Copy);

  auto& Lock = Block.Tail->SpinLockFutex;
  for (uint32_t* const PC : {Load, Copy}) {
    const uint32_t Inst = *PC;
    __atomic_store_n(&Lock, 1, __ATOMIC_RELEASE);
    std::atomic<bool> Done {};
    std::optional<int32_t> Result;
    std::thread Handler {[&] {
      std::array<uint64_t, 32> GPRs {};
      Result = ArchHelpers::Arm64::HandleUnalignedAccess(G.Thread, ArchHelpers::Arm64::UnalignedHandlerType::HalfBarrier,
                                                         reinterpret_cast<uintptr_t>(PC), GPRs.data());
      Done = true;
    }};
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    CHECK(!Done);
    CHECK(*PC == Inst);
    __atomic_store_n(&Lock, 0, __ATOMIC_RELEASE);
    Handler.join();
    CHECK(Result == 0);
    CHECK(Lock == 0);
    CHECK(*PC == ((Inst & 0xC000'03FF) | 0x387F'6800)); // ldr
  }
}
#endif
