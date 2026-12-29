// SPDX-License-Identifier: MIT
/*
 * FEX_BLOCKMAP_DIR: a file that says which guest code each host address held, and when, so that a profiler can record
 * raw host PCs in its signal handler and resolve them later, without calling into FEX or reading its memory.
 *
 * jdrly/wine's dlls/ntdll/unix/heatfex.h reads the file header's magic, version and cursor, and an offline decoder reads
 * the records. Both have copies of these offsets, so version 1 never changes.
 */
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace FEXCore::BlockMap {
constexpr uint64_t FEX_BMAP_MAGIC = 0x3150414d42584546ULL; // "FEXBMAP1"
constexpr uint32_t FEX_BMAP_VERSION = 1;
constexpr uint32_t FEX_BMAP_FLAG_SEALED = 1U << 0;
constexpr uint32_t FEX_BMAP_FLAG_OVERFLOW = 1U << 1;
constexpr uint32_t FEX_BMAP_BLOCK_COPIED = 0x80000000U;
constexpr uint64_t FEX_BMAP_CAPACITY = 64ULL * 1024 * 1024;

enum FexBmapKind : uint32_t {
  FEX_BMAP_KIND_CODEBUF_ALLOC = 1,
  FEX_BMAP_KIND_CODEBUF_RETIRE = 2,
  FEX_BMAP_KIND_JIT_BLOCK = 3,
  FEX_BMAP_KIND_DISPATCHER_RANGE = 4,
  FEX_BMAP_KIND_IMAGE_LOAD = 5,
  FEX_BMAP_KIND_IMAGE_UNLOAD = 6,
};

struct FexBmapFileHeader {
  std::atomic<uint64_t> magic; // Stored last, so a reader that finds it finds the rest of the header too
  uint32_t version;
  uint32_t header_size;
  uint32_t pid;
  std::atomic<uint32_t> flags;
  uint64_t capacity;
  uint32_t timebase_numer;
  uint32_t timebase_denom;
  uint64_t start_ticks;
  char build_id[48];
  uint8_t reserved0[32];
  std::atomic<uint64_t> cursor; // From the start of the file. Passes capacity once a record didn't fit
  std::atomic<uint64_t> dropped;
  std::atomic<uint64_t> next_lifetime;
  uint8_t reserved1[104];
};

struct FexBmapRecordHeader {
  std::atomic<uint64_t> commit; // The offset of the record's end, stored last. 0 while the record isn't complete
  uint64_t ticks;
  uint64_t addr0;
  uint64_t addr1;
  uint32_t kind;
  uint32_t rec_len;
  uint32_t lifetime_id;
  uint32_t aux0;
  uint32_t aux1;
  uint32_t aux2;
  uint32_t aux3;
  uint32_t payload_bytes;
};

static_assert(std::atomic<uint64_t>::is_always_lock_free && sizeof(std::atomic<uint64_t>) == 8);
static_assert(std::atomic<uint32_t>::is_always_lock_free && sizeof(std::atomic<uint32_t>) == 4);

#define FEX_BMAP_FIELD(Type, Field, Offset, Size) \
  static_assert(offsetof(Type, Field) == (Offset) && sizeof(Type::Field) == (Size), #Type "::" #Field)
FEX_BMAP_FIELD(FexBmapFileHeader, magic, 0x00, 8);
FEX_BMAP_FIELD(FexBmapFileHeader, version, 0x08, 4);
FEX_BMAP_FIELD(FexBmapFileHeader, header_size, 0x0C, 4);
FEX_BMAP_FIELD(FexBmapFileHeader, pid, 0x10, 4);
FEX_BMAP_FIELD(FexBmapFileHeader, flags, 0x14, 4);
FEX_BMAP_FIELD(FexBmapFileHeader, capacity, 0x18, 8);
FEX_BMAP_FIELD(FexBmapFileHeader, timebase_numer, 0x20, 4);
FEX_BMAP_FIELD(FexBmapFileHeader, timebase_denom, 0x24, 4);
FEX_BMAP_FIELD(FexBmapFileHeader, start_ticks, 0x28, 8);
FEX_BMAP_FIELD(FexBmapFileHeader, build_id, 0x30, 48);
FEX_BMAP_FIELD(FexBmapFileHeader, reserved0, 0x60, 32);
FEX_BMAP_FIELD(FexBmapFileHeader, cursor, 0x80, 8);
FEX_BMAP_FIELD(FexBmapFileHeader, dropped, 0x88, 8);
FEX_BMAP_FIELD(FexBmapFileHeader, next_lifetime, 0x90, 8);
FEX_BMAP_FIELD(FexBmapFileHeader, reserved1, 0x98, 104);
static_assert(sizeof(FexBmapFileHeader) == 256);

FEX_BMAP_FIELD(FexBmapRecordHeader, commit, 0x00, 8);
FEX_BMAP_FIELD(FexBmapRecordHeader, ticks, 0x08, 8);
FEX_BMAP_FIELD(FexBmapRecordHeader, addr0, 0x10, 8);
FEX_BMAP_FIELD(FexBmapRecordHeader, addr1, 0x18, 8);
FEX_BMAP_FIELD(FexBmapRecordHeader, kind, 0x20, 4);
FEX_BMAP_FIELD(FexBmapRecordHeader, rec_len, 0x24, 4);
FEX_BMAP_FIELD(FexBmapRecordHeader, lifetime_id, 0x28, 4);
FEX_BMAP_FIELD(FexBmapRecordHeader, aux0, 0x2C, 4);
FEX_BMAP_FIELD(FexBmapRecordHeader, aux1, 0x30, 4);
FEX_BMAP_FIELD(FexBmapRecordHeader, aux2, 0x34, 4);
FEX_BMAP_FIELD(FexBmapRecordHeader, aux3, 0x38, 4);
FEX_BMAP_FIELD(FexBmapRecordHeader, payload_bytes, 0x3C, 4);
static_assert(sizeof(FexBmapRecordHeader) == 64);
#undef FEX_BMAP_FIELD

struct Mapping {
  void* Base; // Capacity bytes of zeroes, 8-byte aligned. Never unmapped
  uint64_t Capacity;
  uint32_t PID;
  uint32_t TimebaseNumer;
  uint32_t TimebaseDenom;
  uint64_t StartTicks;
  uint64_t (*Ticks)();
  std::string_view BuildID;
};

struct Record {
  FexBmapKind Kind;
  uint32_t LifetimeID;
  uint64_t Addr0;
  uint64_t Addr1;
  uint32_t Aux0 {};
  uint32_t Aux1 {};
  uint32_t Aux2 {};
  uint32_t Aux3 {};
};

// All offsets are from BlockBegin, the block's JITCodeHeader, as those of the RIP entries are
struct JITBlock {
  uint32_t LifetimeID;
  const uint8_t* BlockBegin;
  uint64_t GuestRIP;
  uint64_t SubblocksEnd;
  uint64_t JumpThunksBegin;
  uint64_t ExecCodeEnd;
  bool Copied;
  uint32_t NumberOfRIPEntries;
  std::span<const uint8_t> RIPEntries;
};

FEX_DEFAULT_VISIBILITY extern std::atomic<FexBmapFileHeader*> ActiveMap;

inline bool Enabled() {
  return ActiveMap.load(std::memory_order_relaxed) != nullptr;
}

// Writes the file header and starts recording. Called once, before the first code buffer exists.
FEX_DEFAULT_VISIBILITY void Enable(const Mapping& Map);

// Marks the file complete. Records of other threads that are still on their way may follow, later ones don't.
FEX_DEFAULT_VISIBILITY void Seal();

// These take no lock and do nothing while the map is off.
FEX_DEFAULT_VISIBILITY void Append(const Record& Rec, std::span<const uint8_t> Payload = {});
FEX_DEFAULT_VISIBILITY void AppendBlock(const JITBlock& Block);
FEX_DEFAULT_VISIBILITY void AppendRange(uint32_t ID, uint64_t Begin, uint64_t End, std::string_view Label);

// The ID of a new code buffer or image, 0 while the map is off
FEX_DEFAULT_VISIBILITY uint32_t NextLifetime();
} // namespace FEXCore::BlockMap
