// SPDX-License-Identifier: MIT
// FEX_NATIVELEAFCALLS, see docs/gw2/adr/0033
#pragma once

#include <FEXCore/HLE/SyscallHandler.h>
#include <FEXCore/fextl/map.h>
#include <FEXCore/fextl/set.h>
#include <FEXCore/fextl/vector.h>

#include <array>
#include <cstdint>
#include <optional>
#include <shared_mutex>
#include <span>
#include <string_view>
#include <utility>

// The bodies in NativeLeaves.S, in its order
#define FEX_NATIVE_LEAVES(X) \
  X(floorf)                  \
  X(floor)                   \
  X(ceilf)                   \
  X(ceil)                    \
  X(sqrtf)                   \
  X(sqrt)                    \
  X(GetCurrentThreadId)      \
  X(GetLastError)            \
  X(memmove)                 \
  X(memset)                  \
  X(memcmp)                  \
  X(strcmp)                  \
  X(D3DXMatrixMultiply)      \
  X(D3DXVec3TransformCoord)  \
  X(EnterCriticalSection)    \
  X(LeaveCriticalSection)    \
  X(wcsicmp)                 \
  X(stricmp)                 \
  X(sinf)                    \
  X(cosf)

extern "C" {
#define X(Name) extern const uint8_t NativeLeaf_##Name[];
FEX_NATIVE_LEAVES(X)
#undef X
extern const uint8_t NativeLeavesBegin[];
extern const uint8_t NativeLeavesEnd[];
}

namespace FEX::Windows {
// The exports of the engine's DLLs that a body in NativeLeaves.S can stand in for
class NativeLeaves {
public:
  struct Export {
    std::string_view DLL; // In lower case
    std::string_view Name;
    const uint8_t* Body;
    bool CanRefuse;
    // The function's code: its size in bytes and the XXH3 in the builds the body was written against
    uint32_t Size;
    std::array<uint64_t, 2> Hashes;
    // Code it jumps to or calls that decides the result, hashed after its own: bytes from the function, and the size
    struct {
      int32_t Offset;
      uint32_t Size;
    } Rest {};
  };

  explicit NativeLeaves(std::span<const Export> KnownExports = EngineExports())
    : KnownExports {KnownExports} {}

  // Adds the exports of a mapped image whose code is what the bodies were written against, and logs the others
  void HandleImageMap(std::string_view Name, uint64_t Address);
  void HandleImageUnmap(uint64_t Address, uint64_t Size);

  // The body for the export at Function, if its code still is what HandleImageMap saw and can't change without a change of
  // protection. The pages it checked join CodePages. Called in a compile.
  std::optional<FEXCore::HLE::NativeLeaf>
  Find(FEXCore::HLE::SyscallHandler& Handler, FEXCore::Core::InternalThreadState* Thread, uint64_t Function, fextl::set<uint64_t>& CodePages);

  static bool Contains(uint64_t HostPC) {
    return HostPC >= reinterpret_cast<uint64_t>(NativeLeavesBegin) && HostPC < reinterpret_cast<uint64_t>(NativeLeavesEnd);
  }

  // The host PC of the blr that called the body a thread is in. No body changes lr.
  static uint64_t CallSite(uint64_t Lr) {
    return Lr - 4;
  }

  // Each body's address and name, in the order of their addresses
  static fextl::vector<std::pair<const uint8_t*, std::string_view>> Bodies();

private:
  static std::span<const Export> EngineExports();

  const std::span<const Export> KnownExports;
  std::shared_mutex Lock;
  fextl::map<uint64_t, const Export*> Exports;
};
} // namespace FEX::Windows
