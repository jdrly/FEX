// SPDX-License-Identifier: MIT
// FEX_NATIVELEAFCALLS, see docs/gw2/adr/0033. Uses nothing of Windows, so that the API tests can build it.
#include "NativeLeaves.h"

#include <FEXCore/Utils/ArchHelpers/Arm64.h>
#include <FEXCore/Utils/LogManager.h>
#include <FEXCore/Utils/TypeDefines.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <mutex>

#include <xxhash.h>

namespace FEX::Windows {
namespace {
constexpr uint32_t MaxCodeSize = 0x800;

template<typename T>
bool Read(uint64_t Address, T* Value) {
  return FEXCore::ArchHelpers::Arm64::FaultSafeCopy(Value, reinterpret_cast<const void*>(Address), sizeof(T)) == sizeof(T);
}

struct CodeRange {
  uint64_t Address, Size;
  bool operator==(const CodeRange&) const = default;
};

struct ExportCode {
  // The x86 entry, the function, the function that one is a jump to, and the rest of its code
  std::array<CodeRange, 4> Ranges;
  uint64_t Hash;
};

// The code behind an ARM64EC export, whose x86 address holds a fast-forward sequence: a hot-patchable prologue, undone and
// followed by a jump to the function. Nothing if it is anything else, such as a hook.
std::optional<ExportCode> ReadExport(uint64_t Address, const NativeLeaves::Export& Export) {
  // mov rax, rsp; mov [rax + 0x20], rbx; push rbp; pop rbp; jmp rel32
  constexpr std::array<uint8_t, 10> Sequence {0x48, 0x8B, 0xC4, 0x48, 0x89, 0x58, 0x20, 0x55, 0x5D, 0xE9};
  std::array<uint8_t, Sequence.size()> Entry;
  int32_t Offset;
  if (!Read(Address, &Entry) || Entry != Sequence || !Read(Address + Entry.size(), &Offset)) {
    return std::nullopt;
  }
  constexpr uint64_t EntrySize = Sequence.size() + sizeof(Offset);
  ExportCode Code {.Ranges = {{{Address, EntrySize}}}};
  uint64_t Function = Address + EntrySize + Offset;

  uint32_t First;
  if (!Read(Function, &First)) {
    return std::nullopt;
  }
  if ((First & 0xFC000000U) == 0x14000000U) {
    Code.Ranges[1] = {Function, sizeof(First)};
    Function += static_cast<int64_t>(static_cast<int32_t>(First << 6) >> 6) * 4;
  }

  Code.Ranges[2] = {Function, Export.Size};
  if (Export.Rest.Size) {
    Code.Ranges[3] = {Function + Export.Rest.Offset, Export.Rest.Size};
  }
  std::array<uint8_t, MaxCodeSize> Bytes;
  uint64_t Size = 0;
  for (size_t i = 2; i < Code.Ranges.size(); ++i) {
    const auto& Range = Code.Ranges[i];
    if (Range.Size > Bytes.size() - Size ||
        FEXCore::ArchHelpers::Arm64::FaultSafeCopy(Bytes.data() + Size, reinterpret_cast<const void*>(Range.Address), Range.Size) != Range.Size) {
      return std::nullopt;
    }
    Size += Range.Size;
  }
  Code.Hash = XXH3_64bits(Bytes.data(), Size);
  return Code;
}

bool HasKnownCode(const NativeLeaves::Export& Export, const std::optional<ExportCode>& Code) {
  return Code && Code->Hash && std::ranges::find(Export.Hashes, Code->Hash) != Export.Hashes.end();
}

// The address of a PE64 image's export, 0 if it has none of the name or forwards it
uint64_t FindExport(uint64_t Base, std::string_view Name) {
  uint16_t DosMagic, OptionalMagic;
  uint32_t NtOffset, NtSignature, SizeOfImage, Directory, DirectorySize, NumNames, Functions, Names, Ordinals;
  // IMAGE_DOS_HEADER, then IMAGE_NT_HEADERS64, whose OptionalHeader is at 0x18, then IMAGE_EXPORT_DIRECTORY
  if (!Read(Base, &DosMagic) || DosMagic != 0x5A4D || !Read(Base + 0x3C, &NtOffset) || !Read(Base + NtOffset, &NtSignature) ||
      NtSignature != 0x4550 || !Read(Base + NtOffset + 0x18, &OptionalMagic) || OptionalMagic != 0x20B ||
      !Read(Base + NtOffset + 0x50, &SizeOfImage) || !Read(Base + NtOffset + 0x88, &Directory) || !Directory ||
      !Read(Base + NtOffset + 0x8C, &DirectorySize) || !Read(Base + Directory + 0x18, &NumNames) ||
      !Read(Base + Directory + 0x1C, &Functions) || !Read(Base + Directory + 0x20, &Names) || !Read(Base + Directory + 0x24, &Ordinals)) {
    return 0;
  }

  // The names are sorted
  uint32_t Begin = 0, End = NumNames;
  while (Begin < End) {
    const uint32_t Middle = Begin + (End - Begin) / 2;
    uint32_t NameOffset;
    if (!Read(Base + Names + uint64_t {Middle} * 4, &NameOffset)) {
      return 0;
    }
    int Order = 0;
    for (size_t i = 0; !Order && i <= Name.size(); ++i) {
      uint8_t Byte;
      if (!Read(Base + NameOffset + i, &Byte)) {
        return 0;
      }
      Order = (i < Name.size() ? static_cast<uint8_t>(Name[i]) : 0) - Byte;
    }
    if (Order < 0) {
      End = Middle;
    } else if (Order > 0) {
      Begin = Middle + 1;
    } else {
      uint16_t Ordinal;
      uint32_t Function;
      if (!Read(Base + Ordinals + uint64_t {Middle} * 2, &Ordinal) || !Read(Base + Functions + uint64_t {Ordinal} * 4, &Function) ||
          Function >= SizeOfImage || Function - Directory < DirectorySize) {
        return 0;
      }
      return Base + Function;
    }
  }
  return 0;
}
} // namespace

// The first hash is Mach9 v0.9.2's. A second one is another build of the same C code: Mach9 v0.9.0's ntdll or my d3dx9.
// kernel32 and vcruntime140 forward or jump to these for the names that aren't here. _wcsicmp and _stricmp only set an
// argument and jump to the code of their _l and _strnicmp_l, and sinf and cosf call musl's __cosdf, __sindf and __rem_pio2f.
std::span<const NativeLeaves::Export> NativeLeaves::EngineExports() {
  static constexpr Export Exports[] = {
    {"ucrtbase.dll", "floorf", NativeLeaf_floorf, false, 168, {0xA9B0FE7FFB96D32D}},
    {"ucrtbase.dll", "floor", NativeLeaf_floor, false, 120, {0x79FD02C663307D40}},
    {"ucrtbase.dll", "ceilf", NativeLeaf_ceilf, false, 148, {0x012FB25F688BC765}},
    {"ucrtbase.dll", "ceil", NativeLeaf_ceil, false, 112, {0x0B6D3A9F64892134}},
    {"ucrtbase.dll", "sqrtf", NativeLeaf_sqrtf, true, 128, {0xFCB652E7B6BFA160}},
    {"ucrtbase.dll", "sqrt", NativeLeaf_sqrt, true, 148, {0x0B716D3C680CFADD}},
    {"kernel32.dll", "GetCurrentThreadId", NativeLeaf_GetCurrentThreadId, false, 12, {0x69C1049BED98D555}},
    {"kernelbase.dll", "GetCurrentThreadId", NativeLeaf_GetCurrentThreadId, false, 12, {0x69C1049BED98D555}},
    {"kernelbase.dll", "GetLastError", NativeLeaf_GetLastError, false, 12, {0x95D792661C7E3085}},
    {"ntdll.dll", "RtlGetLastWin32Error", NativeLeaf_GetLastError, false, 12, {0x95D792661C7E3085}},
    {"ucrtbase.dll", "memmove", NativeLeaf_memmove, true, 1492, {0x9ABEE09B8D53E208}},
    {"ucrtbase.dll", "memcpy", NativeLeaf_memmove, true, 1492, {0x9ABEE09B8D53E208}},
    {"ucrtbase.dll", "memset", NativeLeaf_memset, false, 300, {0xC05ADCB6A6C6F657}},
    {"ucrtbase.dll", "memcmp", NativeLeaf_memcmp, true, 752, {0x654119E884354FA9}},
    {"ucrtbase.dll", "strcmp", NativeLeaf_strcmp, false, 60, {0x66A036F73B500737}},
    {"ucrtbase.dll", "_wcsicmp", NativeLeaf_wcsicmp, true, 8, {0x989BF49DA43CFB2C}, {-0x2C0, 360}},
    {"ucrtbase.dll", "_stricmp", NativeLeaf_stricmp, true, 12, {0x8829CB7B82A1FDE8}, {0x4860, 288}},
    {"ucrtbase.dll", "sinf", NativeLeaf_sinf, true, 516, {0x0EA194000F9AF9C5}, {0x20F8, 604}},
    {"ucrtbase.dll", "cosf", NativeLeaf_cosf, true, 476, {0xE569E675CF0F9ACF}, {0x56CC, 604}},
    {"d3dx9_43.dll", "D3DXMatrixMultiply", NativeLeaf_D3DXMatrixMultiply, true, 752, {0x05E1E169DD4A2A9D, 0x02531697193EAA5D}},
    {"d3dx9_43.dll", "D3DXVec3TransformCoord", NativeLeaf_D3DXVec3TransformCoord, true, 244, {0x62C6EB25BEF947E6, 0x4330CF3FA0E63FBA}},
    {"ntdll.dll", "RtlEnterCriticalSection", NativeLeaf_EnterCriticalSection, true, 340, {0x2C6DD16DC5ED8932, 0x93CE84EA87675C5C}},
    {"ntdll.dll", "RtlLeaveCriticalSection", NativeLeaf_LeaveCriticalSection, true, 256, {0x33F0CCEE0F03029C, 0x4BDB76F05ED3E3F1}},
  };
  return Exports;
}

void NativeLeaves::HandleImageMap(std::string_view Name, uint64_t Address) {
  size_t Known = 0, Total = 0;
  for (const auto& Export : KnownExports) {
    if (!std::ranges::equal(Export.DLL, Name, {}, {}, [](char C) { return C >= 'A' && C <= 'Z' ? C + ('a' - 'A') : C; })) {
      continue;
    }
    ++Total;
    const auto Function = FindExport(Address, Export.Name);
    const auto Code = Function ? ReadExport(Function, Export) : std::nullopt;
    if (!HasKnownCode(Export, Code)) {
      LogMan::Msg::IFmt("FEX: NativeLeafCalls: {}!{} isn't the code I know ({:016x})", Name, Export.Name, Code ? Code->Hash : 0);
      continue;
    }
    ++Known;
    std::unique_lock Guard(Lock);
    Exports[Function] = &Export;
  }
  if (Total) {
    LogMan::Msg::IFmt("FEX: NativeLeafCalls: {} of {} functions in {}", Known, Total, Name);
  }
}

void NativeLeaves::HandleImageUnmap(uint64_t Address, uint64_t Size) {
  std::unique_lock Guard(Lock);
  Exports.erase(Exports.lower_bound(Address), Exports.lower_bound(Address + Size));
}

std::optional<FEXCore::HLE::NativeLeaf>
NativeLeaves::Find(FEXCore::HLE::SyscallHandler& Handler, FEXCore::Core::InternalThreadState* Thread, uint64_t Function,
                   fextl::set<uint64_t>& CodePages) {
  const Export* Export;
  {
    std::shared_lock Guard(Lock);
    const auto It = Exports.find(Function);
    if (It == Exports.end()) {
      return std::nullopt;
    }
    Export = It->second;
  }

  // Before the read that counts, as code read before its page is known could be out of date
  const auto Before = ReadExport(Function, *Export);
  if (!HasKnownCode(*Export, Before)) {
    return std::nullopt;
  }
  fextl::set<uint64_t> Pages;
  for (const auto& Range : Before->Ranges) {
    for (uint64_t Page = Range.Address & FEXCore::Utils::FEX_PAGE_MASK; Page < Range.Address + Range.Size; Page += FEXCore::Utils::FEX_PAGE_SIZE) {
      const auto Info = Handler.QueryGuestExecutableRange(Thread, Page);
      if (Page < Info.Base || Page - Info.Base >= Info.Size || Info.Writable || Info.ValidateCode) {
        return std::nullopt;
      }
      Pages.insert(Page);
    }
  }
  const auto After = ReadExport(Function, *Export);
  if (!HasKnownCode(*Export, After) || After->Ranges != Before->Ranges) {
    return std::nullopt;
  }

  CodePages.insert(Pages.begin(), Pages.end());
  return FEXCore::HLE::NativeLeaf {reinterpret_cast<uint64_t>(Export->Body), Export->CanRefuse};
}

fextl::vector<std::pair<const uint8_t*, std::string_view>> NativeLeaves::Bodies() {
  return {
#define X(Name) {NativeLeaf_##Name, #Name},
    FEX_NATIVE_LEAVES(X)
#undef X
  };
}
} // namespace FEX::Windows
