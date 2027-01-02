// SPDX-License-Identifier: MIT
#pragma once

#include "Interface/Core/X86Tables/X86Tables.h"
#include "Interface/IR/IR.h"

#include <FEXCore/Config/Config.h>
#include <FEXCore/Core/CodeCache.h>
#include <FEXCore/HLE/SyscallHandler.h>
#include <FEXCore/Utils/ThreadPoolAllocator.h>
#include <FEXCore/fextl/map.h>
#include <FEXCore/fextl/set.h>
#include <FEXCore/fextl/vector.h>
#include <FEXCore/fextl/robin_map.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

namespace FEXCore::Context {
class ContextImpl;
}

namespace FEXCore::Frontend {
class Decoder final {
public:
  enum class DecodedBlockStatus {
    SUCCESS,
    INVALID_INST,
    NOEXEC_INST,
    PARTIAL_DECODE_INST,
    BAD_RELOCATION,
    UNIMPLEMENTED_INST,
    BREAKPOINT_0,
    BREAKPOINT_1,
    BREAKPOINT_2,
    BREAKPOINT_3,
  };

  enum class DataMaskType : uint8_t { NONE, MOV, BRANCH, DISP, NOP };

  struct DataMask final {
    uint64_t FieldAddress;
    DataMaskType Type;
    uint8_t ValueSize;
  };

  // New Frontend decoding
  struct DecodedBlocks final {
    uint64_t Entry {};
    uint64_t Size {};
    uint64_t NumInstructions {};
    FEXCore::X86Tables::DecodedInst* DecodedInstructions;
    DecodedBlockStatus BlockStatus;
    bool IsEntryPoint {};
    bool ForceFullSMCDetection {};
    fextl::vector<DataMask> DataMasks;
    // FEX_INLINECALLS (jdrly/gw2-on-mac#408): the entry of the inlined callee this block's code belongs to, 0 for the
    // unit's own code
    uint64_t InlineOrigin {};
    // FEX_INLINECALLS_CLONELEAF (jdrly/gw2-on-mac#739): the return address of the call this copy of a cloned callee's
    // block is for, 0 for every other block
    uint64_t CloneSite {};
    // Polls the suspend doorbell at its start: the header of a loop that contains an inlined call, whose callee's entry
    // no longer polls
    bool SuspendCheck {};
  };

  struct DecodedBlockInformation final {
    uint64_t TotalInstructionCount;
    bool Is64BitMode {};
    // Some of the decoded code lies in a writable executable range. A store into such a range can hit the running
    // code, and inline SMC handling then applies to the whole compiled unit, not only to the block that holds the page.
    bool InWritableRange {};
    // Some of the decoded code lies in a range whose code is validated, see ExecutableRangeInfo::ValidateCode. The
    // blocks with an instruction there have ForceFullSMCDetection.
    bool InValidatedRange {};
    // What the unit was compiled to depends on guest memory outside of its instructions, see CanFollowTargets
    bool FollowsTargets {};
    // By address, then the further copies of cloned callees
    fextl::vector<DecodedBlocks> Blocks;
    fextl::set<uint64_t> EntryPoints;
    fextl::set<uint64_t> CodePages; // Start addresses of all pages touching the block
    // FEX_INLINECALLS: each inlined callee's entry and the return addresses of the calls to it that compile into the unit
    fextl::map<uint64_t, fextl::vector<uint64_t>> InlinedCalls;
    // The same calls, by return address, with the callee's entry
    fextl::map<uint64_t, uint64_t> InlinedCallSites;
    // FEX_INLINECALLS_CLONELEAF: the inlined callees whose blocks are in Blocks once for each call to them
    fextl::set<uint64_t> ClonedCallees;
    // FEX_NATIVELEAFCALLS: the calls that run a native leaf, by their address
    fextl::map<uint64_t, HLE::NativeLeaf> NativeLeafCalls;
  };

  Decoder(FEXCore::Core::InternalThreadState* Thread);
  bool CheckIfCacheable(FEXCore::Core::InternalThreadState&, const uint8_t* InstStream, uint64_t PC, uint64_t MaxInst);

  // With KeepsCode, GetDecodedCode can be used afterwards
  void SetupDecodeInstructionsAtEntry(FEXCore::Core::InternalThreadState* Thread, uint64_t PC, uint64_t MaxInst, bool KeepsCode = false);
  void DecodeLoop(const uint8_t* InstStream, uint64_t GuestPause = 0);

  const DecodedBlockInformation* GetDecodedBlockInfo() const {
    return &BlockInfo;
  }

  uint64_t DecodedMinAddress {};
  uint64_t DecodedMaxAddress {~0ULL};

  void SetExternalBranches(fextl::set<uint64_t>* v) {
    ExternalBranches = v;
  }

  void DelayedDisownBuffer() {
    PoolObject.DelayedDisownBuffer();
  }

  void ValidateDisownedOrFree() const {
    PoolObject.ValidateDisownedOrFree();
  }

  void ResetExecutableRangeCache() {
    ExecutableRangeBase = ExecutableRangeEnd = 0;
  }

  void ClearSmallInlineNegativeCache();

  uint32_t GetInlineRetries() const {
    return InlineRetries;
  }

  uint32_t GetSmallInlineRetries() const {
    return SmallInlineRetries;
  }

  // Whether the instructions decoded from ranges the guest can write to are still in its memory as the decoder read
  // them. The caller has their pages trapped for writes, so the answer holds until a write faults.
  bool WritableCodeUnchanged() const;

  // Whether Code, a copy of the guest's memory at Address, holds every decoded instruction that lies in it as the
  // decoder read it. The decoder keeps all instructions for this only while the disk cache is written.
  bool CodeMatchesDecoded(uint64_t Address, std::span<const uint8_t> Code) const;

  // Whether Code, a copy of the guest's memory at Address, holds what the decoder read of each instruction it decoded
  // at Address. An instruction it didn't keep, see FetchedInst, lies in a range the guest can't write to.
  bool InstMatchesDecoded(uint64_t Address, std::span<const uint8_t> Code);

  // The guest memory of the instructions the decoder decoded, by address, and the bytes it read there one after the other.
  // Nothing if the decoded code isn't a function of them: an instruction couldn't be decoded or fetched, checks itself as
  // it runs, follows its target, or was read twice with a write in between. The two null bytes that end a block aren't in
  // it: the block only ends there, and what follows is looked up when it runs.
  struct DecodedCode {
    fextl::vector<std::pair<uint64_t, uint64_t>> Ranges;
    fextl::vector<uint8_t> Bytes;
  };
  std::optional<DecodedCode> GetDecodedCode();

  // FEX_FOLDCFGDISPATCH: what the slot at SlotAddress points to, if that is a 64-bit x86 image's Control Flow Guard
  // dispatch slot and it holds a `jmp rax` of the same image that a change of its page drops the unit for. The thunk's
  // pages join the unit's CodePages. With FEX_TRUSTREADONLYDATA the slot's page does too where it is read-only, and
  // SlotIsConstant says that the unit goes before the slot can change.
  struct CFGDispatchThunk {
    uint64_t Address;
    bool SlotIsConstant;
  };
  std::optional<CFGDispatchThunk> TrackCFGDispatchThunk(uint64_t SlotAddress);

private:
  // To pass any information from instruction prefixes
  // down into the actual instruction handling machinery.
  struct DecodedHeader {
    uint8_t vvvv; // Encoded operand in a VEX prefix.
    bool w;       // VEX.W bit.
    bool L;       // VEX.L bit (if set then 256 bit operation, if unset then scalar or 128-bit operation)
  };

  FEXCore::Core::InternalThreadState* Thread;
  FEXCore::Context::ContextImpl* CTX;

  FEX_CONFIG_OPT(EnableCodeCacheValidation, ENABLECODECACHEVALIDATION);
  FEX_CONFIG_OPT(EnableCodeCaching, ENABLECODECACHINGWIP);

  DecodedBlockStatus DecodeInstructionImpl(uint64_t PC);
  DecodedBlockStatus DecodeInstructionInto(uint64_t PC, FEXCore::X86Tables::DecodedInst* Out);
  DecodedBlockStatus DecodeInstruction(uint64_t PC);

  void BranchTargetInMultiblockRange();
  bool IsBranchMonoTailcall(uint64_t NumInstructions) const;
  bool InstCanContinue() const;
  // Whether what the unit does may follow from guest memory outside of it, which only its CodePages watch
  bool CanFollowTargets() const;
  // FEX_NATIVELEAFCALLS: whether the instruction is a call that a native leaf stands in for, which then goes to
  // NativeLeafCalls. Every page this follows from joins the unit's CodePages.
  bool TrackNativeLeafCall();

  void AddBranchTarget(uint64_t Target);

  // FEX_INLINECALLS (jdrly/gw2-on-mac#408, #528, #533)
  enum class SmallPreScanResult : uint8_t {
    Accept,
    RejectIntrinsic,
    RejectUnit,
  };
  uint32_t SmallInlineBudget() const;
  bool IsSmallOnlyCallee(uint64_t Origin) const;
  bool IsSmallInlineNegCached(uint64_t Target) const;
  void AddSmallInlineNegCache(uint64_t Target);
  SmallPreScanResult PreScanSmallCallee(uint64_t Target, uint64_t ReturnRIP);
  bool TryInlineCall(uint64_t Target, uint64_t ReturnRIP);
  void RejectInline(uint64_t Origin);
  void RejectSmallInline(uint64_t Origin, bool CacheIntrinsic = false);
  void CheckInlinedCallees();
  void FindLoopsNeedingSuspendCheck();
  void CloneCallees();
  uint64_t BlockOriginOf(uint64_t BlockEntry) const {
    auto It = BlockOrigin.find(BlockEntry);
    return It == BlockOrigin.end() ? 0 : It->second;
  }
  // Whether this unit may inline at all, set up at its entry
  bool InlineEnabled {};
  bool SmallInlineEnabled {};
  // The callee whose code the block being decoded belongs to, 0 for the unit's own code
  uint64_t CurrentOrigin {};
  // Each block's origin, from the first branch that named it or the block it was split from
  fextl::map<uint64_t, uint64_t> BlockOrigin;
  // Blocks the decoder dropped because their first instruction is invalid
  fextl::set<uint64_t> InvalidBlocks;
  // Callees found not to qualify. They stay rejected while the decoder retries the same entry
  fextl::set<uint64_t> InlineRejected;
  fextl::set<uint64_t> SmallInlineCandidates;
  // FEX_INLINECALLS_CLONELEAF (jdrly/gw2-on-mac#739): a callee is cloned with at most this many instructions, none of
  // which is a call, and at most this many calls to it in the unit
  static constexpr size_t MaxCloneInstructions = 16;
  static constexpr size_t MaxCloneSites = 6;
  // The Small candidates whose scan found that they can be cloned
  fextl::set<uint64_t> SmallCloneCandidates;
  fextl::set<uint64_t> SmallInlineRejected;
  // Persistent bounded 2-way negative cache of intrinsically rejected Small targets, cleared on code invalidation
  static constexpr size_t SmallInlineNegCacheSets = 2048;
  fextl::vector<std::array<uint64_t, 2>> SmallInlineNegCache;
  uint64_t InlineRejectedFor {~0ULL};
  bool InlineRetry {};
  bool SmallInlineRetry {};
  uint32_t InlineRetries {};
  uint32_t SmallInlineRetries {};
  const uint8_t* LoopInstStream {};
  // Whether this unit decoded a LOOP/JrCXZ into multiblock range under APFLG (jdrly/gw2-on-mac#397)
  bool HasMultiblockLoopOp {};

  // Whether a unit may be stored, or loaded from a cache keyed on the code between its first and last instruction
  bool UsesCodeCache() const;

  void DetectDataMasks(uint64_t OpAddress, DecodedBlocks& Block);
  void PruneInlinedBranchDataMasks();

  // Check for the number of bytes that are able to be decoded as executable
  // Size: Returns Size if able to decode all bytes.
  // Negative: Number of bytes that failed to decode.
  int32_t CheckRangeExecutable(uint64_t Address, uint64_t Size);

  uint8_t FetchInstBytes(uint8_t Offset, uint8_t Size);
  uint8_t ReadByte();
  std::optional<uint8_t> PeekByte(uint8_t Offset);
  std::pair<uint64_t, bool> ReadData(uint8_t Size);

  void SkipBytes(uint8_t Size) {
    InstructionSize += Size;
  }

  DecodedBlockStatus NormalOp(const FEXCore::X86Tables::X86InstInfo* Info, uint16_t Op, DecodedHeader Options = {});
  DecodedBlockStatus NormalOpHeader(const FEXCore::X86Tables::X86InstInfo* Info, uint16_t Op);

  void DecodeREXIfValid(int8_t ExpectedOffset = -1);

  static constexpr size_t DefaultDecodedBufferSize = 0x10000;
  FEXCore::X86Tables::DecodedInst* DecodedBuffer {};
  Utils::PoolBufferWithTimedRetirement<FEXCore::X86Tables::DecodedInst*, 5000, 500> PoolObject;
  size_t DecodedSize {};
  uint64_t TotalInstructions {};
  uint64_t CurrentCodePage {};
  bool EntryBlock {};
  bool FinalInstruction {};
  uint64_t MaxInst {};
  bool Paused {};
  int64_t BlockResume = -1;
  uint64_t PCOffset {};
  uint64_t BlockStartOffset {};
  bool EraseBlock {};

  uint8_t LastFieldReadOffset;
  uint8_t LastFieldReadSize;

  uint64_t ExecutableRangeBase {};
  uint64_t ExecutableRangeEnd {};
  bool ExecutableRangeWritable {};
  bool ExecutableRangeValidated {};
  // Whether a byte of the instruction being decoded lies in a validated range
  bool InstInValidatedRange {};
  bool HitNonExecutableRange {};
  bool HitBadRelocation {};
  uint32_t HitBreakpoint {~0U};

  struct DecodeStream {
    // Original instruction stream RIP location.
    const uint8_t* InstStream;

    // Adjusted location for FEX actually decodes from.
    const uint8_t* AdjustedInstStream;

    DecodeStream& operator-=(size_t offset) noexcept {
      InstStream -= offset;
      AdjustedInstStream -= offset;
      return *this;
    }

    DecodeStream& operator+=(size_t offset) noexcept {
      InstStream += offset;
      AdjustedInstStream += offset;
      return *this;
    }
  };

  DecodeStream InstStream;
  IR::OpSize GetGPROpSize() const {
    return BlockInfo.Is64BitMode ? IR::OpSize::i64Bit : IR::OpSize::i32Bit;
  }

  static constexpr size_t MAX_INST_SIZE = 15;
  uint8_t InstructionSize {};
  // Contains the full decoded instruction, unless it is a `Thunk` instruction. ReadData stores a whole uint64_t for a
  // field that ends within MAX_INST_SIZE, which the room after that is for.
  std::array<uint8_t, MAX_INST_SIZE + sizeof(uint64_t)> Instruction;
  // Where the bytes in Instruction end that the decoder read from the guest's memory, if before InstructionSize
  uint8_t UnfetchedOffset {};
  // The guest's bytes from InstBytesStart, the AdjustedInstStream of the instruction they were copied for, see
  // FetchInstBytes. The room past MAX_INST_SIZE is for the fields ReadData reads past it, as only ReadByte stops there.
  std::array<uint8_t, 32> InstBytes;
  const uint8_t* InstBytesStart {};
  uint8_t InstBytesSize {};
  // Whether the copy of InstBytes faulted, at InstBytesSize
  bool InstBytesFaulted {};
  uint8_t LastEscapePrefix {};
  FEXCore::X86Tables::DecodedInst* DecodeInst;

  // An instruction and what the decoder read of it. The decoder reads each byte it decodes from once, so the decoded
  // instruction is a function of Bytes alone. Kept for each instruction with a byte in a range the guest can write to,
  // which is Writable, and while the disk cache is written or for KeepsCode for all of them.
  struct FetchedInst {
    uint64_t Address;
    uint8_t Size;
    bool Writable;
    std::array<uint8_t, MAX_INST_SIZE> Bytes;
  };
  fextl::vector<FetchedInst> FetchedInsts;
  // Whether FetchedInsts is sorted by Address, see InstMatchesDecoded
  bool FetchedInstsSorted {};
  // Whether it gets all instructions, for GetDecodedCode
  bool KeepsCode {};

  // This is for multiblock data tracking
  uint64_t EntryPoint {};
  uint64_t MaxCondBranchForward {};
  uint64_t MaxCondBranchBackwards {~0ULL};
  uint64_t SectionMaxAddress {~0ULL};
  uint64_t SectionMinAddress {};
  uint64_t NextBlockStartAddress {~0ULL};

  DecodedBlockInformation BlockInfo;
  fextl::set<uint64_t> CurrentBlockTargets;
  fextl::set<uint64_t> BlocksToDecode;
  fextl::set<uint64_t> VisitedBlocks;
  fextl::set<uint64_t>* ExternalBranches {nullptr};

  const fextl::robin_map<uint32_t, GuestRelocationType>* Relocations {nullptr};

  // ModRM rm decoding
  using DecodeModRMPtr = void (FEXCore::Frontend::Decoder::*)(X86Tables::DecodedOperand* Operand, X86Tables::ModRMDecoded ModRM);
  void DecodeModRM_16(X86Tables::DecodedOperand* Operand, X86Tables::ModRMDecoded ModRM);
  void DecodeModRM_64(X86Tables::DecodedOperand* Operand, X86Tables::ModRMDecoded ModRM);

  static constexpr std::array<DecodeModRMPtr, 2> DecodeModRMs_Disp {
    &FEXCore::Frontend::Decoder::DecodeModRM_64,
    &FEXCore::Frontend::Decoder::DecodeModRM_16,
  };

  const std::array<X86Tables::X86InstInfo, X86Tables::MAX_X87_TABLE_SIZE>* X87Table;

  const std::array<X86Tables::X86InstInfo, X86Tables::MAX_VEX_TABLE_SIZE>* VEXTable {};
  const std::array<X86Tables::X86InstInfo, X86Tables::MAX_VEX_GROUP_TABLE_SIZE>* VEXTableGroup {};

  const DecodeStream AdjustAddrForSpecialRegion(const uint8_t* _InstStream, uint64_t EntryPoint, uint64_t RIP);
};
} // namespace FEXCore::Frontend
