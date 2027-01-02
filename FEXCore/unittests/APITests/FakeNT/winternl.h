// SPDX-License-Identifier: MIT
// What Source/Windows/Common/InvalidationTracker.cpp needs of the Windows headers, for FoldCFGDispatch.cpp, which builds
// it for the host. FakeNT::Memory stands in for the memory manager: it knows one image and the protection of its pages.
#pragma once
#include <FEXCore/Utils/TypeDefines.h>

#include <cstddef>
#include <cstdint>
#include <map>

using ULONG = uint32_t;
using DWORD = uint32_t;
using ACCESS_MASK = uint32_t;
using NTSTATUS = int32_t;
using SIZE_T = size_t;
using HANDLE = void*;
using HMODULE = void*;
using LPCVOID = const void*;

constexpr ULONG PAGE_NOACCESS = 0x01, PAGE_READONLY = 0x02, PAGE_READWRITE = 0x04, PAGE_WRITECOPY = 0x08, PAGE_EXECUTE = 0x10,
                PAGE_EXECUTE_READ = 0x20, PAGE_EXECUTE_READWRITE = 0x40, PAGE_EXECUTE_WRITECOPY = 0x80, PAGE_GUARD = 0x100;
constexpr ULONG PAGE_WINE_TRAP_WRITES = 0;
constexpr ULONG MEM_COMMIT = 0x1000, MEM_RESERVE = 0x2000, MEM_FREE = 0x10000, MEM_PRIVATE = 0x20000, MEM_MAPPED = 0x40000,
                MEM_RESET = 0x80000, MEM_IMAGE = 0x1000000, MEM_RESET_UNDO = 0x1000000;
constexpr ULONG MEM_EXECUTE_OPTION_ENABLE = 0x02;
constexpr ULONG IMAGE_SCN_MEM_EXECUTE = 0x20000000, IMAGE_SCN_MEM_WRITE = 0x80000000;
constexpr ACCESS_MASK PROCESS_QUERY_INFORMATION = 0x0400;
inline const HANDLE INVALID_HANDLE_VALUE = reinterpret_cast<HANDLE>(-1);
constexpr NTSTATUS STATUS_INVALID_INFO_CLASS = static_cast<NTSTATUS>(0xC0000003);
constexpr NTSTATUS STATUS_INVALID_PARAMETER = static_cast<NTSTATUS>(0xC000000D);

struct _MEMORY_BASIC_INFORMATION {
  void* BaseAddress;
  void* AllocationBase;
  ULONG AllocationProtect;
  SIZE_T RegionSize;
  ULONG State, Protect, Type;
};
using MEMORY_BASIC_INFORMATION = _MEMORY_BASIC_INFORMATION;
struct LARGE_INTEGER {
  int64_t QuadPart;
};
enum MEMORY_INFORMATION_CLASS { MemoryBasicInformation, MemoryWineSharedWrite };

namespace FakeNT {
struct Image {
  uint64_t Base {}, Size {};
  ULONG Type {MEM_IMAGE};
  std::map<uint64_t, ULONG> Protect; // By page address
};
inline Image Memory;
} // namespace FakeNT

constexpr bool NT_SUCCESS(NTSTATUS Status) {
  return Status >= 0;
}
inline HANDLE NtCurrentProcess() {
  return nullptr;
}
inline SIZE_T VirtualQuery(LPCVOID, MEMORY_BASIC_INFORMATION*, SIZE_T) {
  return 0;
}
inline NTSTATUS NtQueryVirtualMemory(HANDLE, LPCVOID Address, MEMORY_INFORMATION_CLASS Class, void* Buffer, SIZE_T, SIZE_T*) {
  using namespace FEXCore::Utils;
  if (Class != MemoryBasicInformation) {
    return STATUS_INVALID_INFO_CLASS;
  }
  const auto& Memory = FakeNT::Memory;
  const auto It = Memory.Protect.find(reinterpret_cast<uint64_t>(Address) & FEX_PAGE_MASK);
  if (It == Memory.Protect.end()) {
    return STATUS_INVALID_PARAMETER;
  }
  auto End = It;
  while (End != Memory.Protect.end() && End->second == It->second) {
    ++End;
  }
  const uint64_t EndAddress = End == Memory.Protect.end() ? Memory.Base + Memory.Size : End->first;
  *static_cast<MEMORY_BASIC_INFORMATION*>(Buffer) = {
    .BaseAddress = reinterpret_cast<void*>(It->first),
    .AllocationBase = reinterpret_cast<void*>(Memory.Base),
    .AllocationProtect = PAGE_EXECUTE_WRITECOPY,
    .RegionSize = EndAddress - It->first,
    .State = MEM_COMMIT,
    .Protect = It->second,
    .Type = Memory.Type,
  };
  return 0;
}
inline NTSTATUS NtProtectVirtualMemory(HANDLE, void**, SIZE_T*, ULONG, ULONG*) {
  return STATUS_INVALID_PARAMETER;
}
inline NTSTATUS NtQueryPerformanceCounter(LARGE_INTEGER* Counter, LARGE_INTEGER* Frequency) {
  Counter->QuadPart = 0;
  Frequency->QuadPart = 1;
  return 0;
}

// For Handle.h. A query through a duplicate of the process's handle gives the same answer here.
struct OBJECT_BASIC_INFORMATION {
  ACCESS_MASK GrantedAccess;
};
enum OBJECT_INFORMATION_CLASS { ObjectBasicInformation };
inline NTSTATUS NtQueryObject(HANDLE, OBJECT_INFORMATION_CLASS, void*, ULONG, ULONG*) {
  return STATUS_INVALID_PARAMETER;
}
inline NTSTATUS NtDuplicateObject(HANDLE, HANDLE Handle, HANDLE, HANDLE* Duplicated, ACCESS_MASK, ULONG, ULONG) {
  *Duplicated = Handle;
  return 0;
}
inline NTSTATUS NtClose(HANDLE) {
  return 0;
}

// HandleImageMap isn't called here
struct IMAGE_SECTION_HEADER {
  struct {
    ULONG VirtualSize;
  } Misc;
  ULONG VirtualAddress, SizeOfRawData, Characteristics;
};
struct IMAGE_NT_HEADERS {
  struct {
    uint16_t NumberOfSections;
  } FileHeader;
  struct {
    ULONG SectionAlignment;
  } OptionalHeader;
};
inline IMAGE_NT_HEADERS* RtlImageNtHeader(HMODULE) {
  return nullptr;
}
inline IMAGE_SECTION_HEADER* IMAGE_FIRST_SECTION(IMAGE_NT_HEADERS*) {
  return nullptr;
}
