// SPDX-License-Identifier: MIT
/*
$info$
category: code buffer ~ Thread shared code buffer management
tags: backend|shared
$end_info$
*/
#pragma once

#include <FEXCore/fextl/vector.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

namespace FEXCore::CPU {
/**
 * Where the units go in a code buffer with FEX_HOTCOLDSLAB (jdrly/gw2-on-mac#745).
 *
 * The buffer is a row of 1 MB arenas. The hot code of a unit, its header and blocks, goes up from the start of an
 * arena. Its cold code, which is what EmitJITCode puts behind the blocks as it runs rarely or once, and the literals,
 * goes down from the end of the same arena. What isn't code goes to a buffer that isn't executable.
 *
 *   arena:    | hot 0 | hot 1 | hot 2 |  ->          <-  | cold 2 | cold 1 | cold 0 |
 *   metadata: | Unit 0, JITCodeTail, entries | Unit 1, JITCodeTail, entries | ...
 */
class HotColdSlab final {
public:
  // A conditional branch, an ldr of a literal and an adr reach 1 MB, so from anywhere in an arena to anywhere in it
  static constexpr uint32_t ArenaSize = 1U << 20;

  // In front of each JITCodeTail in the metadata
  struct Unit {
    uint32_t HotSize;
    // From the start of the code buffer
    uint32_t ColdBegin;
    uint32_t ColdSize;
    // Of this, the JITCodeTail and its entries
    uint32_t MetadataSize;
  };
  // Keeps the JITCodeTail aligned
  static_assert(sizeof(Unit) == 16);

  struct Allocation {
    uint8_t* Hot;
    uint8_t* Cold;
    uint8_t* Metadata;
  };

  HotColdSlab(uint8_t* Code, size_t CodeSize);
  HotColdSlab(const HotColdSlab&) = delete;
  HotColdSlab& operator=(const HotColdSlab&) = delete;
  ~HotColdSlab();

  // Lock-free. All sizes are multiples of 16. Nothing if the unit doesn't fit anymore.
  // A unit larger than an arena gets arenas of its own, with its cold code right behind its hot code.
  std::optional<Allocation> Allocate(uint32_t HotSize, uint32_t ColdSize, uint32_t MetadataSize);

  // What JITCodeHeader::OffsetToBlockTail is relative to
  uint8_t* GetMetadataBase() const {
    return Metadata;
  }

  // The unit whose JITCodeHeader is at BlockBegin
  const Unit& GetUnit(const uint8_t* BlockBegin) const;

  // The start of the unit whose hot or cold code has Offset, out of the starts of all units in ascending order
  std::optional<uint32_t> FindUnit(std::span<const uint32_t> Starts, uint32_t Offset) const;

private:
  struct CodeOffsets {
    uint32_t Hot;
    uint32_t Cold;
  };
  std::optional<CodeOffsets> AllocateCode(uint32_t HotSize, uint32_t ColdSize);
  std::optional<CodeOffsets> AllocateArenas(uint32_t HotSize, uint32_t ColdSize);

  uint8_t* const Code;
  // Without the guard page, so the last arena is smaller
  const size_t CodeSize;
  // As large as the code, which no unit's metadata comes near. Only the pages in use take memory.
  uint8_t* const Metadata;

  std::atomic<size_t> MetadataUsed {};
  std::atomic<uint32_t> ActiveArena {};
  // The bytes in use of each arena: hot in the low half and cold in the high half, so that one exchange takes both
  fextl::vector<std::atomic<uint64_t>> ArenaUsed;
};
} // namespace FEXCore::CPU
