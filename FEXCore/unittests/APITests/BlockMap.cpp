// SPDX-License-Identifier: MIT
// FEX_BLOCKMAP_DIR: the records FEXCore writes for its dispatcher, code buffers and blocks, against what it answers itself.
// The file and the writer alone are tested by tests/gw2/native/blockmap.cpp.
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "TestContext.h"

#include "Interface/Context/Context.h"
#include "Interface/Core/CPUBackend.h"
#include "Interface/Core/LookupCache.h"
#include "Utils/variable_length_integer.h"

#include <FEXCore/Config/Config.h>
#include <FEXCore/Core/HostFeatures.h>
#include <FEXCore/Debug/InternalThreadState.h>
#include <FEXCore/Utils/BlockMap.h>

#include <algorithm>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace {
using namespace FEXCore;
constexpr uint64_t CAPACITY = 1024 * 1024;

uint64_t Ticks() {
  return 1;
}

// How far the first entry point is behind the block's header, see EmitJITCode
uint64_t EntryOffset(bool EntryHeaderLookup) {
  return CPU::CPUBackend::FirstEntryPointOffset + (EntryHeaderLookup && !CPU::CPUBackend::NumPaddingWords ? 4 : 0);
}

struct Entry {
  BlockMap::FexBmapKind Kind;
  uint32_t Lifetime;
  uint64_t Addr0, Addr1;
  uint32_t Aux[4];
  std::vector<uint8_t> Payload;
};

struct Map {
  std::unique_ptr<uint64_t[]> Words {new uint64_t[CAPACITY / 8] {}};

  Map() {
    BlockMap::Enable(
      {.Base = Words.get(), .Capacity = CAPACITY, .PID = 1, .TimebaseNumer = 1, .TimebaseDenom = 1, .StartTicks = 1, .Ticks = Ticks, .BuildID = "test"});
  }
  ~Map() {
    BlockMap::Seal();
  }

  std::vector<Entry> Read(std::optional<BlockMap::FexBmapKind> Kind = {}) const {
    std::vector<Entry> Entries;
    const auto* File = reinterpret_cast<const uint8_t*>(Words.get());
    const uint64_t End = reinterpret_cast<const BlockMap::FexBmapFileHeader*>(File)->cursor;
    for (uint64_t Offset = 256; Offset < End;) {
      const auto* Rec = reinterpret_cast<const BlockMap::FexBmapRecordHeader*>(File + Offset);
      REQUIRE(Rec->commit == Offset + Rec->rec_len);
      const auto* Payload = File + Offset + sizeof(*Rec);
      if (!Kind || Rec->kind == *Kind) {
        Entries.push_back({static_cast<BlockMap::FexBmapKind>(Rec->kind),
                           Rec->lifetime_id,
                           Rec->addr0,
                           Rec->addr1,
                           {Rec->aux0, Rec->aux1, Rec->aux2, Rec->aux3},
                           {Payload, Payload + Rec->payload_bytes}});
      }
      Offset += Rec->rec_len;
    }
    return Entries;
  }
};

// The guest address of a host PC, by the decoder's rule
uint64_t Resolve(const Entry& Block, uint64_t HostPC) {
  uint64_t Host = Block.Addr0, Guest = Block.Addr1;
  size_t Offset = 0;
  for (uint32_t i = 0; i < Block.Aux[3]; ++i) {
    uint8_t Bytes[17] {};
    memcpy(Bytes, Block.Payload.data() + Offset, std::min<size_t>(sizeof(Bytes), Block.Payload.size() - Offset));
    const auto Pair = FEXCore::Utils::vl64pair::Decode(Bytes);
    if (HostPC < Host + Pair.IntegerARMPC) {
      break;
    }
    Host += Pair.IntegerARMPC;
    Guest += Pair.IntegerX86RIP;
    Offset += Pair.Size;
  }
  return Guest;
}

struct Emulator {
  HostFeatures Features {};
  fextl::unique_ptr<Context::Context> CTX;
  DummySyscallHandler Syscall;
  DummySignalDelegator Signal;
  Core::InternalThreadState* Thread {};
  Core::CPUState::gdt_segment Gdt[32] {};

  explicit Emulator(bool EntryHeaderLookup, bool HotColdSlab = false, bool ReturnLookupOutOfLine = true) {
    Config::Initialize();
    Config::Load();
    Config::Set(Config::CONFIG_IS64BIT_MODE, "1");
    Config::Set(Config::CONFIG_MULTIBLOCK, "1");
    Config::Set(Config::CONFIG_RETURNLOOKUPOUTOFLINE, ReturnLookupOutOfLine ? "1" : "0");
    Config::Set(Config::CONFIG_ENTRYHEADERLOOKUP, EntryHeaderLookup ? "1" : "0");
    Config::Set(Config::CONFIG_HOTCOLDSLAB, HotColdSlab ? "1" : "0");
    Features.DCacheLineLog2 = 6;
    CTX = Context::Context::CreateNewContext(Features);
    CTX->SetSyscallHandler(&Syscall);
    CTX->SetSignalDelegator(&Signal);
    REQUIRE(CTX->InitCore());
    Thread = CTX->CreateThread(nullptr);
    Init64BitGDT(Thread->CurrentFrame->State, Gdt);
  }
  ~Emulator() {
    CTX->DestroyThread(Thread);
    CTX.reset();
    Config::Shutdown();
  }

  uint64_t Compile(const uint8_t* Code) {
    return static_cast<Context::ContextImpl*>(CTX.get())->CompileBlock(Thread->CurrentFrame, reinterpret_cast<uint64_t>(Code), 0);
  }

  // Checks that Block resolves each host PC from Begin on as FEX does. Returns how often the guest address changes.
  size_t CheckResolves(const Entry& Block, uint64_t Begin) {
    size_t Changes = 0;
    uint64_t Last = 0;
    for (uint64_t PC = Begin; PC < Block.Addr0 + Block.Aux[2]; PC += 4) {
      const uint64_t Guest = Resolve(Block, PC);
      REQUIRE(Guest == CTX->RestoreRIPFromHostPC(Thread, PC));
      Changes += Guest != Last;
      Last = Guest;
    }
    return Changes;
  }
};

// A loop with x87 state, a call and a return: every kind of tail data and a jump thunk
alignas(16) constexpr uint8_t GuestCode[] = {
  0x48, 0xFF, 0xC0,             // inc rax
  0xDD, 0x01,                   // fld qword [rcx]
  0xDC, 0x02,                   // fadd qword [rdx]
  0xDD, 0x19,                   // fstp qword [rcx]
  0x48, 0x85, 0xC9,             // test rcx, rcx
  0x75, 0xF2,                   // jnz the start
  0xE8, 0x01, 0x00, 0x00, 0x00, // call the second ret
  0xC3,                         // ret
  0xC3,                         // ret
};
} // namespace

TEST_CASE("BlockMap - blocks resolve as FEX resolves them") {
  const bool EntryHeaderLookup = GENERATE(true, false);
  Map Map;
  Emulator Emu {EntryHeaderLookup};
  const uint64_t HostEntry = Emu.Compile(GuestCode);
  REQUIRE(HostEntry);

  const auto Blocks = Map.Read(BlockMap::FEX_BMAP_KIND_JIT_BLOCK);
  REQUIRE(Blocks.size() == 1);
  const auto& Block = Blocks[0];
  CHECK(Block.Addr0 == HostEntry - EntryOffset(EntryHeaderLookup));
  CHECK(Block.Addr1 == reinterpret_cast<uint64_t>(GuestCode));
  CHECK(HostEntry < Block.Addr0 + Block.Aux[0]);
  CHECK(Block.Aux[0] < Block.Aux[1]); // The return's out-of-line lookup
  CHECK(Block.Aux[1] < Block.Aux[2]); // The call's jump thunk
  CHECK(Block.Aux[2] < BlockMap::FEX_BMAP_BLOCK_COPIED);
  REQUIRE(Block.Aux[3] > 0);
  REQUIRE(!Block.Payload.empty());

  if (!EntryHeaderLookup) {
    // Running code would have stored it
    Emu.Thread->CurrentFrame->State.InlineJITBlockHeader = Block.Addr0;
  }
  CHECK(Emu.CheckResolves(Block, HostEntry) > 5);
}

TEST_CASE("BlockMap - with FEX_HOTCOLDSLAB a unit has a record for its hot and one for its cold code") {
  // Without the return's lookup the cold code starts with the call's jump thunk. That has no RIP entry of its own, so it
  // maps to the instruction that the hot code ends with.
  const bool ReturnLookup = GENERATE(true, false);
  Map Map;
  Emulator Emu {true, true, ReturnLookup};
  const uint64_t HostEntry = Emu.Compile(GuestCode);
  REQUIRE(HostEntry);

  const auto Blocks = Map.Read(BlockMap::FEX_BMAP_KIND_JIT_BLOCK);
  REQUIRE(Blocks.size() == 2);
  const auto& Hot = Blocks[0];
  const auto& Cold = Blocks[1];
  CHECK(Hot.Addr0 == HostEntry - EntryOffset(true));
  CHECK(Hot.Addr1 == reinterpret_cast<uint64_t>(GuestCode));
  CHECK(Cold.Addr1 == Hot.Addr1);
  CHECK(Cold.Lifetime == Hot.Lifetime);
  // The hot code is blocks alone, and the cold code has none
  CHECK(HostEntry < Hot.Addr0 + Hot.Aux[0]);
  CHECK(Hot.Aux[1] == Hot.Aux[0]);
  CHECK(Hot.Aux[2] == Hot.Aux[0]);
  CHECK(Cold.Addr0 > Hot.Addr0 + Hot.Aux[2]);
  CHECK(Cold.Aux[0] == 0);
  CHECK((Cold.Aux[1] > 0) == ReturnLookup);
  CHECK(Cold.Aux[1] < Cold.Aux[2]); // The call's jump thunk

  CHECK(Emu.CheckResolves(Hot, HostEntry) > 5);
  CHECK(Emu.CheckResolves(Cold, Cold.Addr0) > 0);
}

TEST_CASE("BlockMap - code buffers and the dispatcher") {
  Map Map;
  {
    Emulator Emu {true};
    REQUIRE(Emu.Compile(GuestCode));
    const auto Entries = Map.Read();

    const auto Ranges = Map.Read(BlockMap::FEX_BMAP_KIND_DISPATCHER_RANGE);
    REQUIRE(Ranges.size() > 10);
    std::vector<std::string> Labels;
    for (size_t i = 0; i < Ranges.size(); ++i) {
      CHECK(Ranges[i].Lifetime == i + 1);
      CHECK(Ranges[i].Addr0 < Ranges[i].Addr1);
      CHECK((i == 0 || Ranges[i].Addr0 == Ranges[i - 1].Addr1));
      Labels.emplace_back(Ranges[i].Payload.begin(), Ranges[i].Payload.end());
    }
    const auto& Config = Emu.Signal.GetConfig();
    CHECK(Ranges.front().Addr0 == Config.DispatcherBegin);
    CHECK(Ranges.back().Addr1 == Config.DispatcherEnd);
    const auto Loop = std::ranges::find(Labels, "dispatcher_loop") - Labels.begin();
    REQUIRE(Loop < static_cast<ptrdiff_t>(Labels.size()));
    CHECK(Ranges[Loop].Addr0 == Config.AbsoluteLoopTopAddress);
    CHECK(std::ranges::count(Labels, "l1_lookup") == 1);
    std::ranges::sort(Labels);
    CHECK(std::ranges::adjacent_find(Labels) == Labels.end());

    const auto Allocs = Map.Read(BlockMap::FEX_BMAP_KIND_CODEBUF_ALLOC);
    const auto Block = Map.Read(BlockMap::FEX_BMAP_KIND_JIT_BLOCK).at(0);
    const auto Buffer = std::ranges::find(Allocs, Block.Lifetime, &Entry::Lifetime);
    REQUIRE(Buffer != Allocs.end());
    CHECK(Buffer->Addr0 <= Block.Addr0);
    CHECK(Block.Addr0 + (Block.Aux[2]) <= Buffer->Addr0 + Buffer->Addr1);
    CHECK(Entries.back().Kind == BlockMap::FEX_BMAP_KIND_JIT_BLOCK);
    CHECK(Map.Read(BlockMap::FEX_BMAP_KIND_CODEBUF_RETIRE).empty());

    // The new buffer frees the only one so far, whose range then says nothing about later samples
    Emu.CTX->ClearCodeCache(Emu.Thread);
    CHECK(Map.Read(BlockMap::FEX_BMAP_KIND_CODEBUF_ALLOC).size() == Allocs.size() + 1);
  }
  const auto Allocs = Map.Read(BlockMap::FEX_BMAP_KIND_CODEBUF_ALLOC);
  auto Retires = Map.Read(BlockMap::FEX_BMAP_KIND_CODEBUF_RETIRE);
  REQUIRE(Allocs.size() == Retires.size());
  for (const auto& Alloc : Allocs) {
    const auto Retire = std::ranges::find(Retires, Alloc.Lifetime, &Entry::Lifetime);
    REQUIRE(Retire != Retires.end());
    CHECK(Retire->Addr0 == Alloc.Addr0);
    CHECK(Retire->Addr1 == Alloc.Addr1);
  }
}

TEST_CASE("BlockMap - a copied block keeps its RIP entries only when they are valid") {
  Map Map;
  Emulator Emu {true};
  REQUIRE(Emu.Compile(GuestCode));
  const auto Compiled = Map.Read(BlockMap::FEX_BMAP_KIND_JIT_BLOCK).at(0);

  using Backend = CPU::CPUBackend;
  const auto* Begin = reinterpret_cast<const uint8_t*>(Compiled.Addr0);
  Backend::JITCodeHeader Header;
  memcpy(&Header, Begin, sizeof(Header));
  const uint32_t TailOffset = Header.OffsetToBlockTail;
  Backend::JITCodeTail Tail;
  memcpy(&Tail, Begin + TailOffset, sizeof(Tail));

  alignas(16) uint8_t Bytes[4096];
  REQUIRE(Tail.Size <= sizeof(Bytes));
  memcpy(Bytes, Begin, Tail.Size);

  const auto Load = [&] {
    const auto Code = Emu.Thread->CPUBackend->LoadCachedCode({Bytes, Tail.Size});
    const auto Copied = Map.Read(BlockMap::FEX_BMAP_KIND_JIT_BLOCK).back();
    CHECK(Copied.Addr0 == reinterpret_cast<uint64_t>(Code.BlockBegin));
    CHECK(Copied.Addr0 != Compiled.Addr0);
    CHECK(Copied.Addr1 == Compiled.Addr1);
    CHECK(Copied.Lifetime == Compiled.Lifetime);
    CHECK(Copied.Aux[0] == TailOffset);
    CHECK(Copied.Aux[1] == TailOffset);
    CHECK(Copied.Aux[2] == (TailOffset | BlockMap::FEX_BMAP_BLOCK_COPIED));
    return Copied;
  };

  auto Copied = Load();
  CHECK(Copied.Aux[3] == Compiled.Aux[3]);
  CHECK(Copied.Payload == Compiled.Payload);

  SECTION("more entries than the block has bytes for") {
    Tail.NumberOfRIPEntries = UINT32_MAX;
    memcpy(Bytes + TailOffset, &Tail, sizeof(Tail));
  }
  SECTION("an entry past the code") {
    Utils::vl64pair::Encode(Bytes + TailOffset + Tail.OffsetToRIPEntries, TailOffset + 4, 1ULL << 40);
  }
  SECTION("an entry before the code") {
    Utils::vl64pair::Encode(Bytes + TailOffset + Tail.OffsetToRIPEntries, static_cast<uint64_t>(-4), 0);
  }
  SECTION("entries outside of the block") {
    Tail.OffsetToRIPEntries = UINT32_MAX;
    memcpy(Bytes + TailOffset, &Tail, sizeof(Tail));
  }
  Copied = Load();
  if (memcmp(Bytes, Begin, Tail.Size)) {
    CHECK(Copied.Aux[3] == 0);
    CHECK(Copied.Payload.empty());
  }
}

TEST_CASE("BlockMap - the JIT emits the same code with and without it") {
  const bool EntryHeaderLookup = GENERATE(true, false);
  const auto CompileOne = [&] {
    Emulator Emu {EntryHeaderLookup};
    const uint64_t HostEntry = Emu.Compile(GuestCode);
    REQUIRE(HostEntry);
    const auto* Begin = reinterpret_cast<const uint8_t*>(HostEntry - EntryOffset(EntryHeaderLookup));
    CPU::CPUBackend::JITCodeHeader Header;
    memcpy(&Header, Begin, sizeof(Header));
    CPU::CPUBackend::JITCodeTail Tail;
    memcpy(&Tail, Begin + Header.OffsetToBlockTail, sizeof(Tail));
    std::vector<uint8_t> Code {Begin, Begin + Tail.Size};
    // The exit linker's address, the literal before the tail, is each context's own
    const auto Dispatcher = Emu.Signal.GetConfig();
    size_t Literals = 0;
    for (size_t i = 0; i + 8 <= Header.OffsetToBlockTail; i += 4) {
      uint64_t Value;
      memcpy(&Value, &Code[i], sizeof(Value));
      if (Value >= Dispatcher.DispatcherBegin && Value < Dispatcher.DispatcherEnd) {
        memset(&Code[i], 0, sizeof(Value));
        ++Literals;
      }
    }
    CHECK(Literals == 1);
    return Code;
  };

  REQUIRE(!BlockMap::Enabled());
  const auto Without = CompileOne();
  Map Map;
  const auto With = CompileOne();
  REQUIRE(Map.Read(BlockMap::FEX_BMAP_KIND_JIT_BLOCK).size() == 1);
  CHECK(With == Without);
}
