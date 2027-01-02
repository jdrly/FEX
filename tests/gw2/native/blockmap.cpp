// SPDX-License-Identifier: MIT
// FEX_BLOCKMAP_DIR's writer and its file, without a FEXCore build. .github/gw2/lint.sh builds and runs it:
//   blockmap <an empty directory>
// The records the JIT writes are tested by FEXCore/unittests/APITests/BlockMap.cpp.
#include "UnixLib/FEXUnixLib.h"
#include "Utils/variable_length_integer.h"

#include <FEXCore/Utils/BlockMap.h>

#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <memory>
#include <new>
#include <string>
#include <sys/mman.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace FEXCore::BlockMap;

extern "C" int32_t (*const __wine_unix_call_funcs[])(void*);

static std::atomic<size_t> Allocations;
__attribute__((noinline)) void* operator new(size_t Size) {
  ++Allocations;
  if (void* Ptr = malloc(Size)) {
    return Ptr;
  }
  throw std::bad_alloc {};
}
__attribute__((noinline)) void operator delete(void* Ptr) noexcept {
  free(Ptr);
}
__attribute__((noinline)) void operator delete(void* Ptr, size_t) noexcept {
  free(Ptr);
}

#define CHECK(Cond)                                              \
  do {                                                           \
    if (!(Cond)) {                                               \
      fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #Cond); \
      exit(1);                                                   \
    }                                                            \
  } while (0)

static std::atomic<uint64_t> Clock {1000};
static uint64_t TestTicks() {
  return Clock.fetch_add(1, std::memory_order_relaxed);
}

struct Memory {
  explicit Memory(uint64_t Capacity)
    : Words(new uint64_t[Capacity / 8] {}) {
    Enable({.Base = Words.get(),
            .Capacity = Capacity,
            .PID = 42,
            .TimebaseNumer = 125,
            .TimebaseDenom = 3,
            .StartTicks = 7,
            .Ticks = TestTicks,
            .BuildID = "a build id that is longer than the 48 bytes the header has for it"});
  }
  ~Memory() {
    Seal();
  }
  const uint8_t* Bytes() const {
    return reinterpret_cast<const uint8_t*>(Words.get());
  }
  const FexBmapFileHeader& Header() const {
    return *reinterpret_cast<const FexBmapFileHeader*>(Words.get());
  }
  std::unique_ptr<uint64_t[]> Words;
};

template<typename T>
static T Load(const uint8_t* Ptr) {
  T Value;
  memcpy(&Value, Ptr, sizeof(Value));
  return Value;
}

// What the offline decoder does: the records up to the first that isn't complete
static std::vector<const uint8_t*> Decode(const uint8_t* File) {
  std::vector<const uint8_t*> Records;
  const uint64_t Capacity = Load<uint64_t>(File + 0x18);
  for (uint64_t Offset = Load<uint32_t>(File + 0x0C); Capacity - Offset >= 64;) {
    const uint64_t Commit = reinterpret_cast<const FexBmapRecordHeader*>(File + Offset)->commit.load(std::memory_order_acquire);
    if (!Commit) {
      break;
    }
    const uint32_t Length = Load<uint32_t>(File + Offset + 0x24);
    CHECK(Length >= 64 && Commit == Offset + Length);
    Records.push_back(File + Offset);
    Offset += Length;
  }
  return Records;
}

static void TestLayout() {
  Memory Map {4096};
  const uint8_t* File = Map.Bytes();
  CHECK(!memcmp(File, "FEXBMAP1", 8));
  CHECK(Load<uint32_t>(File + 0x08) == 1);
  CHECK(Load<uint32_t>(File + 0x0C) == 256);
  CHECK(Load<uint32_t>(File + 0x10) == 42);
  CHECK(Load<uint32_t>(File + 0x14) == 0);
  CHECK(Load<uint64_t>(File + 0x18) == 4096);
  CHECK(Load<uint32_t>(File + 0x20) == 125);
  CHECK(Load<uint32_t>(File + 0x24) == 3);
  CHECK(Load<uint64_t>(File + 0x28) == 7);
  CHECK(strlen(reinterpret_cast<const char*>(File + 0x30)) == 47);
  CHECK(Load<uint64_t>(File + 0x80) == 256);
  CHECK(Load<uint64_t>(File + 0x90) == 1);
  CHECK(NextLifetime() == 1 && NextLifetime() == 2);

  // Pairs of each encoded size, forwards and backwards in the guest's code
  const std::array<std::pair<uint64_t, int64_t>, 5> Pairs {{{8, 0}, {4, 3}, {64, -20}, {4096, 100000}, {4, -(1LL << 40)}}};
  uint8_t Entries[5 * 17];
  size_t Size = 0;
  for (auto [Host, Guest] : Pairs) {
    Size += FEXCore::Utils::vl64pair::Encode(Entries + Size, Host, static_cast<uint64_t>(Guest));
  }
  AppendBlock({.LifetimeID = 2,
               .BlockBegin = reinterpret_cast<const uint8_t*>(0x10000),
               .GuestRIP = 0x140001000,
               .SubblocksEnd = 0x40,
               .JumpThunksBegin = 0x50,
               .ExecCodeEnd = 0x60,
               .Copied = true,
               .NumberOfRIPEntries = Pairs.size(),
               .RIPEntries = {Entries, Size}});
  AppendRange(3, 0x1000, 0x2000, "l1_lookup");

  const auto Records = Decode(File);
  CHECK(Records.size() == 2);
  const uint8_t* Block = Records[0];
  CHECK(Block == File + 256);
  CHECK(Load<uint64_t>(Block + 0x08) >= 1000);
  CHECK(Load<uint64_t>(Block + 0x10) == 0x10000);
  CHECK(Load<uint64_t>(Block + 0x18) == 0x140001000);
  CHECK(Load<uint32_t>(Block + 0x20) == 3);
  CHECK(Load<uint32_t>(Block + 0x24) == ((64 + Size + 7) & ~7ULL));
  CHECK(Load<uint32_t>(Block + 0x28) == 2);
  CHECK(Load<uint32_t>(Block + 0x2C) == 0x40);
  CHECK(Load<uint32_t>(Block + 0x30) == 0x50);
  CHECK(Load<uint32_t>(Block + 0x34) == (0x60 | 0x80000000U));
  CHECK(Load<uint32_t>(Block + 0x38) == Pairs.size());
  CHECK(Load<uint32_t>(Block + 0x3C) == Size);
  const uint8_t* Entry = Block + 64;
  for (auto [Host, Guest] : Pairs) {
    const auto Decoded = FEXCore::Utils::vl64pair::Decode(Entry);
    CHECK(Decoded.IntegerARMPC == Host && Decoded.IntegerX86RIP == static_cast<uint64_t>(Guest));
    Entry += Decoded.Size;
  }
  CHECK(Entry == Block + 64 + Size);

  CHECK(Load<uint32_t>(Records[1] + 0x20) == 4 && Load<uint32_t>(Records[1] + 0x28) == 3);
  CHECK(Load<uint32_t>(Records[1] + 0x3C) == 9 && !memcmp(Records[1] + 64, "l1_lookup", 9));

  // An offset that would reach the copied flag
  AppendBlock({.LifetimeID = 2,
               .BlockBegin = nullptr,
               .GuestRIP = 0,
               .SubblocksEnd = 0,
               .JumpThunksBegin = 0,
               .ExecCodeEnd = 0x80000000,
               .Copied = false,
               .NumberOfRIPEntries = 0,
               .RIPEntries = {}});
  CHECK(Decode(File).size() == 2);
  CHECK(Load<uint64_t>(File + 0x88) == 1 && Load<uint32_t>(File + 0x14) == FEX_BMAP_FLAG_OVERFLOW);

  Seal();
  CHECK(Load<uint32_t>(File + 0x14) == (FEX_BMAP_FLAG_OVERFLOW | FEX_BMAP_FLAG_SEALED));
  AppendRange(4, 0, 1, "late");
  CHECK(Decode(File).size() == 2);
}

static void TestCapacity() {
  // Room for the header, one record of 72 bytes and 56 more
  Memory Map {384};
  AppendRange(1, 0, 1, "12345678");
  AppendRange(2, 0, 1, "");
  AppendRange(3, 0, 1, "");
  CHECK(Decode(Map.Bytes()).size() == 1);
  CHECK(Map.Header().dropped == 2);
  CHECK(Map.Header().flags == FEX_BMAP_FLAG_OVERFLOW);
  for (size_t i = 256 + 72; i < 384; ++i) {
    CHECK(Map.Bytes()[i] == 0);
  }
}

static void TestCapacityExact() {
  Memory Map {256 + 64};
  AppendRange(1, 0, 1, "");
  CHECK(Decode(Map.Bytes()).size() == 1 && Map.Header().dropped == 0 && Map.Header().flags == 0);
}

// A record that was reserved and never finished ends what can be read
static void TestTorn() {
  Memory Map {4096};
  AppendRange(1, 0, 1, "");
  const_cast<FexBmapFileHeader&>(Map.Header()).cursor.fetch_add(64);
  AppendRange(2, 0, 1, "");
  CHECK(Decode(Map.Bytes()).size() == 1);
}

// Writers against a reader that takes only complete records, into a map that is too small for all of them
static void TestConcurrent() {
  constexpr uint32_t Writers = 8;
  constexpr uint32_t PerWriter = 20000;
  Memory Map {8 * 1024 * 1024};
  const auto Verify = [&](const std::vector<const uint8_t*>& Records) {
    std::array<uint32_t, Writers> Next {};
    for (const uint8_t* Rec : Records) {
      const uint32_t Writer = Load<uint32_t>(Rec + 0x28);
      const uint64_t Index = Load<uint64_t>(Rec + 0x10);
      const uint32_t Size = Load<uint32_t>(Rec + 0x3C);
      CHECK(Writer < Writers && Index == Next[Writer]++);
      CHECK(Load<uint64_t>(Rec + 0x18) == ~Index && Size == Index % 61);
      for (uint32_t i = 0; i < Size; ++i) {
        CHECK(Rec[64 + i] == static_cast<uint8_t>(Writer * 31 + Index));
      }
    }
  };

  std::vector<std::thread> Threads;
  std::atomic<uint32_t> Running {Writers};
  for (uint32_t Writer = 0; Writer < Writers; ++Writer) {
    Threads.emplace_back([&, Writer] {
      for (uint64_t Index = 0; Index < PerWriter; ++Index) {
        std::array<uint8_t, 61> Payload;
        Payload.fill(static_cast<uint8_t>(Writer * 31 + Index));
        Append({.Kind = FEX_BMAP_KIND_IMAGE_LOAD, .LifetimeID = Writer, .Addr0 = Index, .Addr1 = ~Index}, {Payload.data(), Index % 61});
      }
      --Running;
    });
  }
  while (Running) {
    Verify(Decode(Map.Bytes()));
  }
  for (auto& Thread : Threads) {
    Thread.join();
  }

  const auto Records = Decode(Map.Bytes());
  Verify(Records);
  CHECK(Map.Header().dropped > 0);
  CHECK(Records.size() + Map.Header().dropped == Writers * PerWriter);
}

static size_t FilesIn(const std::string& Path) {
  size_t Count = 0;
  DIR* Dir = opendir(Path.c_str());
  CHECK(Dir);
  while (const auto* Entry = readdir(Dir)) {
    Count += Entry->d_name[0] != '.';
  }
  closedir(Dir);
  return Count;
}

static void TestDisabled(const std::string& Dir) {
  const size_t Before = Allocations;
  CHECK(!Enabled());
  CHECK(NextLifetime() == 0);
  AppendRange(1, 0, 1, "nothing");
  AppendBlock({.LifetimeID = 0,
               .BlockBegin = nullptr,
               .GuestRIP = 0,
               .SubblocksEnd = 1ULL << 31,
               .JumpThunksBegin = 0,
               .ExecCodeEnd = 0,
               .Copied = false,
               .NumberOfRIPEntries = 0,
               .RIPEntries = {}});
  Seal();
  CHECK(Allocations == Before);
  CHECK(FilesIn(Dir) == 0);
}

static int32_t Open(FEXUnixLib_OpenBlockMapArgs& Args) {
  return __wine_unix_call_funcs[static_cast<uint32_t>(FEXUnixLibFunctions::OpenBlockMap)](&Args);
}

static void TestFile(const std::string& Dir) {
  const auto Refused = [](const std::string& Path, uint64_t Capacity = FEX_BMAP_CAPACITY, uint64_t MinAddress = 0) {
    FEXUnixLib_OpenBlockMapArgs Args {};
    Args.Directory = Path.c_str();
    Args.Capacity = Capacity;
    Args.MinAddress = MinAddress;
    return Open(Args) != 0 && !Args.Base;
  };
  const std::string Real = Dir + "/real", Link = Dir + "/link", Plain = Dir + "/plain";
  const std::string File = Real + "/fex-blockmap-" + std::to_string(getpid()) + ".bin";
  CHECK(!mkdir(Real.c_str(), 0700));
  CHECK(!symlink(Real.c_str(), Link.c_str()));
  close(open(Plain.c_str(), O_CREAT | O_WRONLY, 0600));

  CHECK(Refused(""));
  CHECK(Refused("/"));
  CHECK(Refused("relative"));
  CHECK(Refused(Dir + "/missing"));
  CHECK(Refused(Plain));
  CHECK(Refused(Link));
  CHECK(Refused(Link + "/"));
  CHECK(!chmod(Real.c_str(), 0770) && Refused(Real));
  CHECK(!chmod(Real.c_str(), 0702) && Refused(Real));
  CHECK(!chmod(Real.c_str(), 0700));
  CHECK(Refused(Real, 1ULL << 60));                               // No disk has the room
  CHECK(Refused(Real, FEX_BMAP_CAPACITY, 0xFFFF'0000'0000'0000)); // No mapping can be that high
  CHECK(FilesIn(Real) == 0);

  CHECK(!symlink(Plain.c_str(), File.c_str()) && Refused(Real));
  struct stat Stat {};
  CHECK(!stat(Plain.c_str(), &Stat) && Stat.st_size == 0);
  CHECK(!unlink(File.c_str()));

  FEXUnixLib_OpenBlockMapArgs Args {};
  const std::string WithSlash = Real + "/";
  Args.Directory = WithSlash.c_str();
  Args.Capacity = FEX_BMAP_CAPACITY;
  CHECK(Open(Args) == 0 && Args.Base);
  CHECK(Args.PID == static_cast<uint32_t>(getpid()) && Args.TimebaseNumer && Args.TimebaseDenom);
  CHECK(!lstat(File.c_str(), &Stat) && S_ISREG(Stat.st_mode));
  CHECK((Stat.st_mode & 07777) == 0600 && Stat.st_size == 67108864);

  FEXUnixLib_GetBlockMapTicksArgs Ticks {};
  CHECK(__wine_unix_call_funcs[static_cast<uint32_t>(FEXUnixLibFunctions::GetBlockMapTicks)](&Ticks) == 0);
  CHECK(Args.StartTicks && Ticks.Ticks >= Args.StartTicks);

  // What is written through the mapping is in the file, and an existing file stays as it is
  Enable({.Base = Args.Base,
          .Capacity = Args.Capacity,
          .PID = Args.PID,
          .TimebaseNumer = 1,
          .TimebaseDenom = 1,
          .StartTicks = Args.StartTicks,
          .Ticks = TestTicks,
          .BuildID = "test"});
  AppendRange(1, 0x1000, 0x2000, "range");
  CHECK(Refused(Real));
  Seal();
  uint8_t Head[256 + 72];
  const int FD = open(File.c_str(), O_RDONLY);
  CHECK(read(FD, Head, sizeof(Head)) == static_cast<ssize_t>(sizeof(Head)));
  close(FD);
  CHECK(!memcmp(Head, "FEXBMAP1", 8) && Load<uint32_t>(Head + 0x14) == FEX_BMAP_FLAG_SEALED);
  CHECK(Load<uint64_t>(Head + 0x80) == sizeof(Head) && Load<uint64_t>(Head + 256) == sizeof(Head));
  CHECK(!memcmp(Head + 256 + 64, "range", 5));
  CHECK(!munmap(Args.Base, Args.Capacity));
}

int main(int argc, char** argv) {
  CHECK(argc == 2);
  TestDisabled(argv[1]);
  TestLayout();
  TestCapacity();
  TestCapacityExact();
  TestTorn();
  TestConcurrent();
  TestFile(argv[1]);
  puts("blockmap: every check passed");
}
