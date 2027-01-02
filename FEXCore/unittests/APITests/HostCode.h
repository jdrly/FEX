// SPDX-License-Identifier: MIT
// The host code the JIT made of a guest block, for the API tests that look at it.
#pragma once

#include <catch2/catch_test_macros.hpp>

#include "Interface/Context/Context.h"

#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Debug/InternalThreadState.h>
#include <FEXCore/Utils/BlockMap.h>

#include <aarch64/disasm-aarch64.h>

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

// The offsets the JIT records for each block. A block's own tail has them only with FEX_SUSPENDWITHOUTPOLL.
class BlockRecords {
public:
  BlockRecords() {
    FEXCore::BlockMap::Enable({.Base = Words.get(),
                               .Capacity = CAPACITY,
                               .PID = 1,
                               .TimebaseNumer = 1,
                               .TimebaseDenom = 1,
                               .StartTicks = 1,
                               .Ticks = [] { return uint64_t {1}; },
                               .BuildID = "test"});
  }
  ~BlockRecords() {
    FEXCore::BlockMap::Seal();
  }
  BlockRecords(const BlockRecords&) = delete;
  BlockRecords& operator=(const BlockRecords&) = delete;

  // The end of the block's instructions: its jump thunks, which hold addresses, and its literals follow.
  uintptr_t CodeEnd(uintptr_t BlockBegin) const {
    const auto* File = reinterpret_cast<const uint8_t*>(Words.get());
    const auto* Header = reinterpret_cast<const FEXCore::BlockMap::FexBmapFileHeader*>(File);
    REQUIRE(Header->dropped.load() == 0);
    uintptr_t End = 0;
    for (uint64_t Offset = Header->header_size; Offset < Header->cursor;) {
      const auto* Rec = reinterpret_cast<const FEXCore::BlockMap::FexBmapRecordHeader*>(File + Offset);
      REQUIRE(Rec->commit == Offset + Rec->rec_len);
      if (Rec->kind == FEXCore::BlockMap::FEX_BMAP_KIND_JIT_BLOCK && Rec->addr0 == BlockBegin) {
        End = BlockBegin + Rec->aux1;
      }
      Offset += Rec->rec_len;
    }
    REQUIRE(End != 0);
    return End;
  }

private:
  static constexpr uint64_t CAPACITY = 1024 * 1024;
  std::unique_ptr<uint64_t[]> Words {new uint64_t[CAPACITY / sizeof(uint64_t)] {}};
};

inline std::vector<std::string> DisassembleBlock(FEXCore::Context::Context* CTX, FEXCore::Core::InternalThreadState* Thread,
                                                 const BlockRecords& Records, uintptr_t HostEntry) {
  CTX->SyncCurrentBlock(Thread, HostEntry);
  const uintptr_t BlockBegin = Thread->CurrentFrame->State.InlineJITBlockHeader;
  REQUIRE(BlockBegin != 0);
  const uintptr_t CodeEnd = Records.CodeEnd(BlockBegin);
  REQUIRE(CodeEnd > HostEntry);
  std::vector<std::string> Lines;

  vixl::aarch64::Decoder Decoder;
  vixl::aarch64::Disassembler Disasm;
  Decoder.AppendVisitor(&Disasm);

  for (uintptr_t PC = HostEntry; PC < CodeEnd; PC += 4) {
    const auto* Inst = reinterpret_cast<const vixl::aarch64::Instruction*>(PC);
    Disasm.MapCodeAddress(PC, Inst);
    Decoder.Decode(Inst);
    Lines.emplace_back(Disasm.GetOutput());
  }
  return Lines;
}
