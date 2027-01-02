// SPDX-License-Identifier: MIT
#include <FEXCore/Utils/BlockMap.h>

#include <algorithm>
#include <cstring>

namespace FEXCore::BlockMap {
constinit std::atomic<FexBmapFileHeader*> ActiveMap {};
static constinit uint64_t (*Ticks)() {};

static void Drop(FexBmapFileHeader* Map) {
  Map->dropped.fetch_add(1, std::memory_order_relaxed);
  Map->flags.fetch_or(FEX_BMAP_FLAG_OVERFLOW, std::memory_order_release);
}

void Enable(const Mapping& Map) {
  auto* Header = static_cast<FexBmapFileHeader*>(Map.Base);
  Header->version = FEX_BMAP_VERSION;
  Header->header_size = sizeof(FexBmapFileHeader);
  Header->pid = Map.PID;
  Header->capacity = Map.Capacity;
  Header->timebase_numer = Map.TimebaseNumer;
  Header->timebase_denom = Map.TimebaseDenom;
  Header->start_ticks = Map.StartTicks;
  memcpy(Header->build_id, Map.BuildID.data(), std::min(Map.BuildID.size(), sizeof(Header->build_id) - 1));
  Header->cursor.store(sizeof(FexBmapFileHeader), std::memory_order_relaxed);
  Header->next_lifetime.store(1, std::memory_order_relaxed);
  Header->magic.store(FEX_BMAP_MAGIC, std::memory_order_release);

  Ticks = Map.Ticks;
  ActiveMap.store(Header, std::memory_order_release);
}

void Seal() {
  if (auto* Map = ActiveMap.exchange(nullptr, std::memory_order_acq_rel)) {
    Map->flags.fetch_or(FEX_BMAP_FLAG_SEALED, std::memory_order_release);
  }
}

void Append(const Record& Rec, std::span<const uint8_t> Payload) {
  auto* Map = ActiveMap.load(std::memory_order_acquire);
  if (!Map) {
    return;
  }

  // Also keeps every length below in 32 bits
  if (Payload.size() > FEX_BMAP_CAPACITY) {
    Drop(Map);
    return;
  }

  const uint64_t Length = (sizeof(FexBmapRecordHeader) + Payload.size() + 7) & ~7ULL;
  // Before the reservation: a thread killed in this Unix call would leave a record without a commit, where decoders stop
  const uint64_t Now = Ticks();
  const uint64_t Position = Map->cursor.fetch_add(Length, std::memory_order_acq_rel);
  if (Position >= Map->capacity || Length > Map->capacity - Position) {
    Drop(Map);
    return;
  }

  uint8_t* Destination = reinterpret_cast<uint8_t*>(Map) + Position;
  auto* Header = reinterpret_cast<FexBmapRecordHeader*>(Destination);
  Header->ticks = Now;
  Header->addr0 = Rec.Addr0;
  Header->addr1 = Rec.Addr1;
  Header->kind = Rec.Kind;
  Header->rec_len = static_cast<uint32_t>(Length);
  Header->lifetime_id = Rec.LifetimeID;
  Header->aux0 = Rec.Aux0;
  Header->aux1 = Rec.Aux1;
  Header->aux2 = Rec.Aux2;
  Header->aux3 = Rec.Aux3;
  Header->payload_bytes = static_cast<uint32_t>(Payload.size());
  if (!Payload.empty()) {
    memcpy(Destination + sizeof(FexBmapRecordHeader), Payload.data(), Payload.size());
  }
  Header->commit.store(Position + Length, std::memory_order_release);
}

void AppendBlock(const JITBlock& Block) {
  // Bit 31 of the last offset is the copied flag
  if (std::max({Block.SubblocksEnd, Block.JumpThunksBegin, Block.ExecCodeEnd}) >= FEX_BMAP_BLOCK_COPIED) {
    if (auto* Map = ActiveMap.load(std::memory_order_acquire)) {
      Drop(Map);
    }
    return;
  }

  Append(
    {
      .Kind = FEX_BMAP_KIND_JIT_BLOCK,
      .LifetimeID = Block.LifetimeID,
      .Addr0 = reinterpret_cast<uint64_t>(Block.BlockBegin),
      .Addr1 = Block.GuestRIP,
      .Aux0 = static_cast<uint32_t>(Block.SubblocksEnd),
      .Aux1 = static_cast<uint32_t>(Block.JumpThunksBegin),
      .Aux2 = static_cast<uint32_t>(Block.ExecCodeEnd) | (Block.Copied ? FEX_BMAP_BLOCK_COPIED : 0),
      .Aux3 = Block.NumberOfRIPEntries,
    },
    Block.RIPEntries);
}

void AppendRange(uint32_t ID, uint64_t Begin, uint64_t End, std::string_view Label) {
  Append({.Kind = FEX_BMAP_KIND_DISPATCHER_RANGE, .LifetimeID = ID, .Addr0 = Begin, .Addr1 = End},
         {reinterpret_cast<const uint8_t*>(Label.data()), Label.size()});
}

uint32_t NextLifetime() {
  auto* Map = ActiveMap.load(std::memory_order_acquire);
  return Map ? static_cast<uint32_t>(Map->next_lifetime.fetch_add(1, std::memory_order_relaxed)) : 0;
}
} // namespace FEXCore::BlockMap
