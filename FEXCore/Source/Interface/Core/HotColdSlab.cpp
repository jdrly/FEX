// SPDX-License-Identifier: MIT
#include "Interface/Core/CPUBackend.h"
#include "Interface/Core/HotColdSlab.h"

#include <FEXCore/Utils/AllocatorHooks.h>
#include <FEXCore/Utils/LogManager.h>
#include <FEXCore/Utils/MathUtils.h>

#include <algorithm>

namespace FEXCore::CPU {
HotColdSlab::HotColdSlab(uint8_t* Code, size_t CodeSize)
  : Code {Code}
  , CodeSize {CodeSize}
  , Metadata {static_cast<uint8_t*>(FEXCore::Allocator::VirtualAlloc(CodeSize))}
  , ArenaUsed(FEXCore::AlignUp(CodeSize, ArenaSize) / ArenaSize) {
  LOGMAN_THROW_A_FMT(!!Metadata, "Couldn't allocate the metadata of a code buffer");
  FEXCore::Allocator::VirtualName("FEXMem_JITMetadata", Metadata, CodeSize);
}

HotColdSlab::~HotColdSlab() {
  FEXCore::Allocator::VirtualFree(Metadata, CodeSize);
}

std::optional<HotColdSlab::Allocation> HotColdSlab::Allocate(uint32_t HotSize, uint32_t ColdSize, uint32_t MetadataSize) {
  LOGMAN_THROW_A_FMT((HotSize | ColdSize | MetadataSize) % 16 == 0, "Units need to be 16B aligned!");

  const size_t MetadataOffset = MetadataUsed.fetch_add(MetadataSize, std::memory_order_relaxed);
  if (MetadataOffset + MetadataSize > CodeSize) {
    return std::nullopt;
  }
  const auto Offsets = HotSize + ColdSize > ArenaSize ? AllocateArenas(HotSize, ColdSize) : AllocateCode(HotSize, ColdSize);
  if (!Offsets) {
    return std::nullopt;
  }
  return Allocation {Code + Offsets->Hot, Code + Offsets->Cold, Metadata + MetadataOffset};
}

std::optional<HotColdSlab::CodeOffsets> HotColdSlab::AllocateCode(uint32_t HotSize, uint32_t ColdSize) {
  uint32_t Index = ActiveArena.load(std::memory_order_relaxed);
  while (Index < ArenaUsed.size()) {
    const size_t Begin = size_t {Index} * ArenaSize;
    const size_t End = std::min(Begin + ArenaSize, CodeSize);

    uint64_t Used = ArenaUsed[Index].load(std::memory_order_relaxed);
    while (true) {
      const auto Hot = static_cast<uint32_t>(Used);
      const auto Cold = static_cast<uint32_t>(Used >> 32);
      if (size_t {Hot} + Cold + HotSize + ColdSize > End - Begin) {
        break;
      }
      if (ArenaUsed[Index].compare_exchange_weak(Used, uint64_t {Cold + ColdSize} << 32 | (Hot + HotSize), std::memory_order_relaxed)) {
        return CodeOffsets {static_cast<uint32_t>(Begin + Hot), static_cast<uint32_t>(End - Cold - ColdSize)};
      }
    }

    // Of the threads that find this arena full, one moves on to the next, so none is skipped
    if (ActiveArena.compare_exchange_strong(Index, Index + 1, std::memory_order_relaxed)) {
      ++Index;
    }
  }
  return std::nullopt;
}

std::optional<HotColdSlab::CodeOffsets> HotColdSlab::AllocateArenas(uint32_t HotSize, uint32_t ColdSize) {
  const size_t Size = size_t {HotSize} + ColdSize;
  const auto Count = static_cast<uint32_t>(FEXCore::AlignUp(Size, ArenaSize) / ArenaSize);

  // The active arena can have units already
  uint32_t Index = ActiveArena.load(std::memory_order_relaxed);
  size_t Begin;
  do {
    Begin = (size_t {Index} + 1) * ArenaSize;
    if (Begin + Size > CodeSize) {
      return std::nullopt;
    }
  } while (!ActiveArena.compare_exchange_weak(Index, Index + 1 + Count, std::memory_order_relaxed));
  return CodeOffsets {static_cast<uint32_t>(Begin), static_cast<uint32_t>(Begin + HotSize)};
}

const HotColdSlab::Unit& HotColdSlab::GetUnit(const uint8_t* BlockBegin) const {
  const auto Header = reinterpret_cast<const CPUBackend::JITCodeHeader*>(BlockBegin);
  return *reinterpret_cast<const Unit*>(Metadata + Header->OffsetToBlockTail - sizeof(Unit));
}

std::optional<uint32_t> HotColdSlab::FindUnit(std::span<const uint32_t> Starts, uint32_t Offset) const {
  const auto Contains = [&](uint32_t Start) {
    const auto& Unit = GetUnit(Code + Start);
    return Offset - Start < Unit.HotSize || Offset - Unit.ColdBegin < Unit.ColdSize;
  };

  const auto Next = std::upper_bound(Starts.begin(), Starts.end(), Offset);
  if (Next != Starts.begin() && Contains(*(Next - 1))) {
    return *(Next - 1);
  }

  // The cold code of an arena's units is in the reverse order of their hot code
  const auto Arena = FEXCore::AlignDown(Offset, ArenaSize);
  const auto First = std::lower_bound(Starts.begin(), Next, Arena);
  const auto It = std::partition_point(First, Next, [&](uint32_t Start) { return GetUnit(Code + Start).ColdBegin > Offset; });
  if (It != Next && Contains(*It)) {
    return *It;
  }
  return std::nullopt;
}
} // namespace FEXCore::CPU
