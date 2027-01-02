// SPDX-License-Identifier: MIT
#include "Interface/Core/LookupCache.h"
#include "Interface/Core/SharedCodeBufferManager.h"

#include <FEXCore/fextl/memory.h>
#include <FEXCore/Utils/AllocatorHooks.h>
#include <FEXCore/Utils/BlockMap.h>
#include <FEXCore/Utils/LogManager.h>
#include <FEXCore/Utils/MathUtils.h>

#include <algorithm>

#ifndef _WIN32
#include <FEXCore/Utils/PrctlUtils.h>
#endif

namespace FEXCore::CPU {
static constexpr size_t INITIAL_CODE_SIZE = 1024 * 1024 * 16;
// We don't want to move above 128MB atm because that means we will have to encode longer jumps
static constexpr size_t MAX_CODE_SIZE = 1024 * 1024 * 128;

CodeBuffer::CodeBuffer(size_t Size, bool ShouldBeNamed, bool SplitHotCold)
  : AllocatedSize(Size) {
  Ptr = static_cast<uint8_t*>(FEXCore::Allocator::VirtualAllocJIT(Size));
  LOGMAN_THROW_A_FMT(!!Ptr, "Couldn't allocate code buffer");

  // Protect the last page of the allocated buffer to trigger SIGSEGV on write access
  uintptr_t LastPageAddr = AlignDown(reinterpret_cast<uintptr_t>(Ptr) + Size - 1, FEXCore::Utils::FEX_PAGE_SIZE);
  if (!FEXCore::Allocator::VirtualProtect(reinterpret_cast<void*>(LastPageAddr), FEXCore::Utils::FEX_PAGE_SIZE,
                                          FEXCore::Allocator::ProtectOptions::None)) {
    LogMan::Msg::EFmt("Failed to mprotect last page of code buffer.");
  }

  if (ShouldBeNamed) {
    FEXCore::Allocator::VirtualName("FEXMemJIT", Ptr, Size);
  }

  // Huge-pages reduce the amount of iTLB misses dramatically when it works.
  FEXCore::Allocator::VirtualTHPControl(Ptr, Size, FEXCore::Allocator::THPControl::Enable);

  LookupCache = fextl::make_unique<GuestToHostMap>();

  CodeBufferEnd = Ptr + UsableSize();
  CodeBufferOffset = Ptr;

  if (SplitHotCold) {
    Slab = fextl::make_unique<HotColdSlab>(Ptr, UsableSize());
  }

  if (BlockMap::Enabled()) {
    BlockMapLifetime = BlockMap::NextLifetime();
    BlockMap::Append(
      {.Kind = BlockMap::FEX_BMAP_KIND_CODEBUF_ALLOC, .LifetimeID = BlockMapLifetime, .Addr0 = reinterpret_cast<uint64_t>(Ptr), .Addr1 = UsableSize()});
  }
}

CodeBuffer::~CodeBuffer() {
  if (FreeCallback) {
    FreeCallback(reinterpret_cast<uint64_t>(Ptr), reinterpret_cast<uint64_t>(Ptr) + UsableSize());
  }
  if (BlockMapLifetime) {
    // Before the free, after which another thread's new buffer can have this address
    BlockMap::Append(
      {.Kind = BlockMap::FEX_BMAP_KIND_CODEBUF_RETIRE, .LifetimeID = BlockMapLifetime, .Addr0 = reinterpret_cast<uint64_t>(Ptr), .Addr1 = UsableSize()});
  }
  FEXCore::Allocator::VirtualFree(Ptr, AllocatedSize);
}

void CodeBuffer::RegisterBlock(const uint8_t* BlockBegin) {
  const auto Offset = static_cast<uint32_t>(BlockBegin - Ptr);
  while (BlockStartsLock.test_and_set(std::memory_order_acquire)) {
  }
  // Blocks are allocated in ascending order, but a concurrent compile can register out of order
  auto It = BlockStarts.end();
  while (It != BlockStarts.begin() && *(It - 1) > Offset) {
    --It;
  }
  if (It == BlockStarts.begin() || *(It - 1) != Offset) {
    BlockStarts.insert(It, Offset);
  }
  BlockStartsLock.clear(std::memory_order_release);
}

const uint8_t* CodeBuffer::FindBlock(uintptr_t Address) {
  const auto Base = reinterpret_cast<uintptr_t>(Ptr);
  if (Address < Base || Address >= Base + UsableSize()) {
    return nullptr;
  }
  const auto Offset = Address - Base;
  const uint8_t* Result = nullptr;
  while (BlockStartsLock.test_and_set(std::memory_order_acquire)) {
  }
  if (Slab) {
    if (const auto Start = Slab->FindUnit(BlockStarts, static_cast<uint32_t>(Offset))) {
      Result = Ptr + *Start;
    }
  } else if (auto It = std::upper_bound(BlockStarts.begin(), BlockStarts.end(), Offset); It != BlockStarts.begin()) {
    Result = Ptr + *(It - 1);
  }
  BlockStartsLock.clear(std::memory_order_release);
  return Result;
}

SharedCodeBufferManager::SharedCodeBufferManager() {
  FEX_CONFIG_OPT(GlobalJITNaming, GLOBALJITNAMING);
  FEX_CONFIG_OPT(LibraryJITNaming, LIBRARYJITNAMING);
  FEX_CONFIG_OPT(BlockJITNaming, BLOCKJITNAMING);

  // Only name the JIT buffers if perf JIT naming is disabled.
  // `perf top` prefers VMA names over the JIT symbols file for some reason.
  // Breaks memory tracking when naming is enabled, but it's a debug feature so it isn't expected to be enabled by default.
  NameJITBuffers = !(GlobalJITNaming || LibraryJITNaming || BlockJITNaming);
}

fextl::shared_ptr<CodeBuffer> SharedCodeBufferManager::AllocateNew(size_t Size) {
#ifndef _WIN32
  // MDWE (Memory-Deny-Write-Execute) is a new Linux 6.3 feature.
  // It's equivalent to systemd's `MemoryDenyWriteExecute` but implemented entirely in the kernel.
  //
  // MDWE prevents applications from creating RWX memory mappings.
  // This prevents FEX from doing anything JIT related, as FEX uses RWX for JIT memory mappings.
  //
  // A potential workaround to make FEX work with MDWE is to call mprotect every time we need to write or modify code.
  // Alternatively, FEX could use a memory mirror where one half is mapped as RW and the other is RX.
  //
  // Once MDWE is enabled with the prctl, the feature is sealed and it can /NOT/ be turned off.
  //
  // Status of MDWE is queried through prctl using `PR_GET_MDWE`:
  // -1: The kernel doesn't support MDWE
  // 0: MDWE is supported but disabled
  // >0: MDWE is enabled, hence prohibiting RWX mappings
  int MDWE = ::prctl(PR_GET_MDWE, 0, 0, 0, 0);
  if (MDWE != -1 && MDWE != 0) {
    LogMan::Msg::EFmt("MDWE was set to 0x{:x} which means FEX can't allocate executable memory", MDWE);
  }
#endif

  auto Buffer = fextl::make_shared<CodeBuffer>(Size, NameJITBuffers, SplitHotCold);

  {
    // Outlives the lock: this can be the last reference to the previous buffer, which is then unmapped
    auto Previous = Buffer;
    std::scoped_lock lk {LatestLock};
    Latest.swap(Previous);
  }

  OnCodeBufferAllocated(Buffer);

  return Buffer;
}

// The first buffer's size, from InitialCodeBufferMB (jdrly/gw2-on-mac#112). Each resize throws all
// translated code away, so a larger start saves the discards below it. Read once per process, when
// the first buffer is allocated.
static size_t InitialCodeSize() {
  FEX_CONFIG_OPT(InitialCodeBufferMB, INITIALCODEBUFFERMB);
  const uint32_t MB = InitialCodeBufferMB;
  switch (MB) {
  case 16:
  case 32:
  case 64:
  case 128: return size_t {MB} * 1024 * 1024;
  default:
    LogMan::Msg::EFmt("InitialCodeBufferMB is {}, not 16, 32, 64 or 128: the code buffer starts at 16 MB", MB);
    return INITIAL_CODE_SIZE;
  }
}

fextl::shared_ptr<CodeBuffer> SharedCodeBufferManager::GetLatest() {
  {
    std::scoped_lock lk {LatestLock};
    if (Latest) {
      return Latest;
    }
  }
  return AllocateNew(InitialCodeSize());
}

fextl::shared_ptr<CodeBuffer> SharedCodeBufferManager::StartLargerCodeBuffer() {
  size_t NewCodeBufferSize {};
  {
    std::scoped_lock lk {LatestLock};
    if (Latest) {
      NewCodeBufferSize = std::min<size_t>(Latest->TotalAllocationSize() * 2, MAX_CODE_SIZE);
    }
  }
  return AllocateNew(NewCodeBufferSize ? NewCodeBufferSize : InitialCodeSize());
}

fextl::shared_ptr<CodeBuffer> SharedCodeBufferManager::StartMaximalCodeBuffer() {
  return AllocateNew(MAX_CODE_SIZE);
}
} // namespace FEXCore::CPU
