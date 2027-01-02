// SPDX-License-Identifier: MIT
// FEX_NATIVELEAFCALLS: the bodies of Source/Windows/ARM64EC/NativeLeaves.S, assembled for AArch64 and run in the
// simulator, and guest calls that run them, through the Windows build's own InvalidationTracker and NativeLeaves over
// FakeNT. This host's JIT keeps the guest's registers elsewhere than the ARM64EC one, so its calls go through a shim.
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "FakeNT/winternl.h"
#include "../../../Source/Windows/Common/InvalidationTracker.cpp"
#include "../../../Source/Windows/ARM64EC/NativeLeaves.cpp"
#include "../../../Source/Windows/Common/SuspendRelocator.h"
#include "TestContext.h"

#include "Interface/Context/Context.h"
#include "Interface/Core/Frontend.h"
#include "Interface/Core/LookupCache.h"

#include <CodeEmitter/Emitter.h>
#include <CodeEmitter/Registers.h>
#include <FEXCore/Config/Config.h>
#include <FEXCore/Core/HostFeatures.h>
#include <FEXCore/Debug/InternalThreadState.h>
#include <FEXCore/Utils/TypeDefines.h>

#include <aarch64/disasm-aarch64.h>
#include <aarch64/simulator-aarch64.h>

#include <array>
#include <bit>
#include <cmath>
#include <csetjmp>
#include <csignal>
#include <cstring>
#include <elf.h>
#include <fstream>
#include <functional>
#include <initializer_list>
#include <iterator>
#include <map>
#include <optional>
#include <random>
#include <regex>
#include <string>
#include <sys/mman.h>
#include <unordered_map>
#include <vector>

// Only their addresses count here. Bodies gives the code of each.
extern "C" {
#define X(Name) const uint8_t NativeLeaf_##Name[4] {};
FEX_NATIVE_LEAVES(X)
#undef X
const uint8_t NativeLeavesBegin[4] {};
const uint8_t NativeLeavesEnd[4] {};
}

namespace {
constexpr uint64_t PAGE = FEXCore::Utils::FEX_PAGE_SIZE;
using FEX::Windows::NativeLeaves;

uint8_t* Map(uint64_t Size) {
  void* const Memory = mmap(nullptr, Size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  REQUIRE(Memory != MAP_FAILED);
  return static_cast<uint8_t*>(Memory);
}

// The assembled bodies, by name
struct Assembled {
  std::vector<uint32_t> Text;
  std::map<std::string, uint64_t> Symbols;

  Assembled() {
    std::ifstream File(NATIVE_LEAVES_OBJECT, std::ios::binary);
    const std::vector<char> Data((std::istreambuf_iterator<char>(File)), {});
    REQUIRE(Data.size() > sizeof(Elf64_Ehdr));
    const auto Load = [&]<typename T>(uint64_t Offset, T* Value) {
      REQUIRE(Offset + sizeof(T) <= Data.size());
      memcpy(Value, Data.data() + Offset, sizeof(T));
    };
    Elf64_Ehdr Header;
    Load(0, &Header);
    REQUIRE(Header.e_machine == EM_AARCH64);
    std::vector<Elf64_Shdr> Sections(Header.e_shnum);
    for (size_t i = 0; i < Sections.size(); ++i) {
      Load(Header.e_shoff + i * sizeof(Elf64_Shdr), &Sections[i]);
    }
    for (const auto& Section : Sections) {
      REQUIRE(Section.sh_type != SHT_RELA);
      if (Section.sh_type == SHT_PROGBITS && (Section.sh_flags & SHF_EXECINSTR) && Section.sh_size) {
        REQUIRE(Text.empty());
        Text.resize(Section.sh_size / 4);
        memcpy(Text.data(), Data.data() + Section.sh_offset, Section.sh_size);
      }
    }
    for (const auto& Section : Sections) {
      for (uint64_t i = 0; Section.sh_type == SHT_SYMTAB && i < Section.sh_size; i += sizeof(Elf64_Sym)) {
        Elf64_Sym Symbol;
        Load(Section.sh_offset + i, &Symbol);
        if (ELF64_ST_BIND(Symbol.st_info) == STB_GLOBAL) {
          Symbols[Data.data() + Sections[Section.sh_link].sh_offset + Symbol.st_name] = reinterpret_cast<uint64_t>(Text.data()) + Symbol.st_value;
        }
      }
    }
  }

  uint64_t Body(std::string_view Name) const {
    return Symbols.at("NativeLeaf_" + std::string {Name});
  }
};

const Assembled& Code() {
  static const Assembled Instance;
  return Instance;
}

// Runs Work and gives the address of the memory fault that ended it, if one did
sigjmp_buf FaultJump;
void* volatile FaultAddress;

std::optional<uint64_t> CatchFault(const std::function<void()>& Work) {
  struct sigaction Action {}, Old {};
  Action.sa_sigaction = [](int, siginfo_t* Info, void*) {
    FaultAddress = Info->si_addr;
    siglongjmp(FaultJump, 1);
  };
  Action.sa_flags = SA_SIGINFO | SA_NODEFER;
  sigaction(SIGSEGV, &Action, &Old);
  std::optional<uint64_t> Result;
  if (sigsetjmp(FaultJump, 1) == 0) {
    Work();
  } else {
    Result = reinterpret_cast<uint64_t>(FaultAddress);
  }
  sigaction(SIGSEGV, &Old, nullptr);
  return Result;
}

using V128 = std::array<uint64_t, 2>;

// The TEB fields the bodies read, for the thread with this ID
constexpr uint32_t THREAD_ID = 0x1234;
constexpr uint32_t LAST_ERROR = 0x80070005;
struct TEB {
  std::array<uint8_t, 0x100> Data {};
  TEB() {
    memcpy(&Data[0x48], &THREAD_ID, 4);
    memcpy(&Data[0x68], &LAST_ERROR, 4);
  }
};

struct Result {
  uint64_t X8 {};
  V128 V0 {};
  bool Z {};
  std::optional<uint64_t> Fault;
};

// Calls a body as the ARM64EC JIT does, with a value of its own in every register, and checks the register contract
class Caller {
public:
  Caller()
    : Simulator {&Decoder, stdout, vixl::aarch64::SimStack().Allocate()} {}

  Result Call(std::string_view Name, std::array<uint64_t, 4> X = {}, std::array<V128, 4> V = {}) {
    CAPTURE(Name, X);
    using namespace vixl::aarch64;
    Simulator.ResetState();
    std::array<uint64_t, 31> GPRs;
    std::array<V128, 32> FPRs;
    for (unsigned i = 0; i < GPRs.size(); ++i) {
      GPRs[i] = i < X.size() ? X[i] : i == 18 ? reinterpret_cast<uint64_t>(&Teb) : 0xA5A5'0000'0000'0000 + i * 0x1'0001'0001;
      if (i != 30) {
        Simulator.WriteXRegister(i, GPRs[i]);
      }
    }
    for (unsigned i = 0; i < FPRs.size(); ++i) {
      FPRs[i] = i < V.size() ? V[i] : V128 {0x5A5A'0000'0000'0000ULL + i, 0xC3C3'0000'0000'0000 + i};
      Simulator.WriteQRegister(i, std::bit_cast<decltype(Simulator.ReadQRegister(0))>(FPRs[i]));
    }
    const auto SP = Simulator.ReadXRegister(31, Reg31IsStackPointer);
    const auto LR = Simulator.ReadXRegister(30);

    Result R;
    const uint64_t Body = Code().Body(Name);
    R.Fault = CatchFault([&] { Simulator.RunFrom(reinterpret_cast<const Instruction*>(Body)); });
    R.X8 = Simulator.ReadXRegister(8);
    R.V0 = std::bit_cast<V128>(Simulator.ReadQRegister(0));
    R.Z = Simulator.ReadZ();

    const auto SameX = [&](unsigned i) { return static_cast<uint64_t>(Simulator.ReadXRegister(i)) == GPRs[i]; };
    const auto SameV = [&](unsigned i) { return std::bit_cast<V128>(Simulator.ReadQRegister(i)) == FPRs[i]; };
    std::string Changed;
    for (const unsigned i : {6, 7, 9, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29}) {
      Changed += SameX(i) ? "" : " x" + std::to_string(i);
    }
    for (unsigned i = 6; i < 16; ++i) {
      Changed += SameV(i) ? "" : " v" + std::to_string(i);
    }
    if (Simulator.ReadXRegister(31, Reg31IsStackPointer) != SP || Simulator.ReadXRegister(30) != LR) {
      Changed += " sp or lr";
    }
    // What a call that refused or faulted still needs
    const bool Refused = !R.Fault && !R.Z && CanRefuse(Name);
    for (unsigned i = 0; i < 4 && (Refused || R.Fault); ++i) {
      Changed += SameX(i) ? "" : " argument x" + std::to_string(i);
      Changed += SameV(i) ? "" : " argument v" + std::to_string(i);
    }
    for (const unsigned i : {4, 5, 8}) {
      Changed += !Refused || SameX(i) ? "" : " x" + std::to_string(i) + " of a refused call";
    }
    for (const unsigned i : {4, 5}) {
      Changed += !Refused || SameV(i) ? "" : " v" + std::to_string(i) + " of a refused call";
    }
    CHECK(Changed == "");
    return R;
  }

  // Runs Work in the next call, before the first casal
  void BeforeCASAL(std::function<void()> Work) {
    Interloper.Work = std::move(Work);
    Decoder.PrependVisitor(&Interloper);
  }

  static bool CanRefuse(std::string_view Name) {
    static constexpr std::string_view Never[] = {"floorf", "floor",  "ceilf", "ceil", "GetCurrentThreadId", "GetLastError",
                                                 "memset", "strcmp"};
    return std::ranges::find(Never, Name) == std::end(Never);
  }

private:
  struct final : vixl::aarch64::DecoderVisitor {
    void Visit(vixl::aarch64::Metadata*, const vixl::aarch64::Instruction* Instr) override {
      if (Work && (Instr->GetInstructionBits() & 0xFFE0FC00) == 0x88E0FC00) {
        std::exchange(Work, nullptr)();
      }
    }
    std::function<void()> Work;
  } Interloper;
  TEB Teb;
  vixl::aarch64::Decoder Decoder;
  vixl::aarch64::Simulator Simulator;
};

template<typename T>
uint64_t Arg(T* Pointer) {
  return reinterpret_cast<uint64_t>(Pointer);
}

// What Wine's C code does, on the bits, for any FPCR
template<typename Float, typename Bits, int Mantissa, bool Up>
Bits Round(Bits Value) {
  constexpr int Width = sizeof(Bits) * 8;
  constexpr int Bias = (1 << (Width - Mantissa - 2)) - 1;
  const int Exponent = static_cast<int>((Value >> Mantissa) & (2 * Bias + 1)) - Bias;
  const bool Negative = Value >> (Width - 1);
  if (Exponent >= Mantissa) {
    return Value;
  }
  if (Exponent < 0) {
    if (!(Value << 1)) {
      return Value;
    }
    if (Up) {
      return Negative ? std::bit_cast<Bits>(Float(-0.0)) : std::bit_cast<Bits>(Float(1.0));
    }
    return Negative ? std::bit_cast<Bits>(Float(-1.0)) : 0;
  }
  const Bits Mask = ((Bits {1} << Mantissa) - 1) >> Exponent;
  if (Value & Mask) {
    Value += Negative != Up ? Mask : 0;
    Value &= ~Mask;
  }
  return Value;
}

constexpr uint32_t FloatCases[] = {
  0x00000000, 0x80000000, 0x00000001, 0x80000001, 0x007FFFFF, 0x807FFFFF, 0x00800000, 0x80800000, 0x3EFFFFFF, 0x3F000000, 0xBF000000,
  0x3F7FFFFF, 0xBF7FFFFF, 0x3F800000, 0xBF800000, 0x3F800001, 0xBF800001, 0x3FC00000, 0xBFC00000, 0x40490FDB, 0xC0490FDB, 0x4AFFFFFF,
  0xCAFFFFFF, 0x4B000000, 0xCB000001, 0x7F7FFFFF, 0xFF7FFFFF, 0x7F800000, 0xFF800000, 0x7FC00000, 0xFFC00001, 0x7F800001, 0xFFA00000,
};
constexpr uint64_t DoubleCases[] = {
  0x0000000000000000, 0x8000000000000000, 0x0000000000000001, 0x8000000000000001, 0x000FFFFFFFFFFFFF, 0x800FFFFFFFFFFFFF,
  0x0010000000000000, 0x8010000000000000, 0x3FE0000000000000, 0xBFE0000000000000, 0x3FEFFFFFFFFFFFFF, 0xBFEFFFFFFFFFFFFF,
  0x3FF0000000000000, 0xBFF0000000000000, 0x3FF8000000000000, 0xBFF8000000000000, 0x400921FB54442D18, 0xC00921FB54442D18,
  0x432FFFFFFFFFFFFF, 0xC32FFFFFFFFFFFFF, 0x4330000000000000, 0xC330000000000001, 0x7FEFFFFFFFFFFFFF, 0xFFEFFFFFFFFFFFFF,
  0x7FF0000000000000, 0xFFF0000000000000, 0x7FF8000000000000, 0xFFF8000000000001, 0x7FF0000000000001, 0xFFF4000000000000,
};

struct CriticalSection {
  uint64_t DebugInfo {0x1111};
  int32_t LockCount {-1};
  int32_t RecursionCount {};
  uint64_t OwningThread {};
  uint64_t LockSemaphore {0x2222};
  uint64_t SpinCount {4000};
  bool operator==(const CriticalSection&) const = default;
};
} // namespace

TEST_CASE("NativeLeaf - no instruction names a register outside the contract") {
  using namespace vixl::aarch64;
  Decoder Decoder;
  Disassembler Disassembler;
  Decoder.AppendVisitor(&Disassembler);
  // Of the others, x18 is only the base of a load, and lr and sp are only read
  const std::regex Register(R"(\b([xwbhsdqv])(\d+)\b|\b(sp|wsp|lr)\b)");
  const std::regex Allowed(R"(ldr w(8|11), \[x18, #(72|104)\]|cmp sp, #0x0 \(0\))");
  for (const auto& Word : Code().Text) {
    if (Arg(&Word) == Code().Symbols.at("NativeLeavesConstants")) {
      break;
    }
    Decoder.Decode(reinterpret_cast<const Instruction*>(&Word));
    const std::string Text = Disassembler.GetOutput();
    if (std::regex_match(Text, Allowed)) {
      continue;
    }
    for (std::sregex_iterator It(Text.begin(), Text.end(), Register), End; It != End; ++It) {
      CAPTURE(Text);
      REQUIRE((*It)[2].matched);
      const int Number = std::stoi((*It)[2]);
      const bool GPR = (*It)[1] == "x" || (*It)[1] == "w";
      CHECK((GPR ? Number <= 5 || Number == 8 || (Number >= 10 && Number <= 12) : Number <= 5 || Number >= 16));
    }
  }
}

TEST_CASE("NativeLeaf - the bodies' list is in the order of their code") {
  uint64_t Last = Code().Symbols.at("NativeLeavesBegin");
  for (const auto& [_, Name] : NativeLeaves::Bodies()) {
    CAPTURE(Name);
    const auto Body = Code().Body(Name);
    CHECK((Body > Last || Name == "floorf"));
    Last = Body;
  }
  CHECK(Code().Symbols.at("NativeLeavesConstants") > Last);
  CHECK(Code().Symbols.size() == NativeLeaves::Bodies().size() + 3);
  CHECK(Code().Symbols.at("NativeLeavesEnd") == Arg(Code().Text.data() + Code().Text.size()));
}

TEST_CASE("NativeLeaf - floor, ceil and sqrt") {
  Caller C;
  std::mt19937_64 Random(1);
  std::vector<uint32_t> Floats(std::begin(FloatCases), std::end(FloatCases));
  std::vector<uint64_t> Doubles(std::begin(DoubleCases), std::end(DoubleCases));
  for (int i = 0; i < 2000; ++i) {
    // Half of them with an exponent for which there is something to round
    const uint64_t Bits = Random();
    Floats.push_back(i & 1 ? Bits : (Bits & 0x80FFFFFF) | (0x3E000000 + ((Bits >> 32) % 0x0E) * 0x1000000));
    Doubles.push_back(i & 1 ? Bits : (Bits & 0x800FFFFFFFFFFFFF) | ((0x3FD + Bits % 56) << 52));
  }

  for (const uint32_t Value : Floats) {
    CAPTURE(Value);
    const std::array<V128, 4> V {V128 {Value}};
    CHECK(static_cast<uint32_t>(C.Call("floorf", {}, V).V0[0]) == Round<float, uint32_t, 23, false>(Value));
    CHECK(static_cast<uint32_t>(C.Call("ceilf", {}, V).V0[0]) == Round<float, uint32_t, 23, true>(Value));
    const auto Root = C.Call("sqrtf", {}, V);
    // -0.0 is the native function's too, which returns it
    REQUIRE(Root.Z == (Value <= 0x7F800000));
    if (Root.Z) {
      CHECK(Root.V0 == V128 {std::bit_cast<uint32_t>(std::sqrt(std::bit_cast<float>(Value)))});
    }
  }
  for (const uint64_t Value : Doubles) {
    CAPTURE(Value);
    const std::array<V128, 4> V {V128 {Value}};
    CHECK(C.Call("floor", {}, V).V0[0] == Round<double, uint64_t, 52, false>(Value));
    CHECK(C.Call("ceil", {}, V).V0[0] == Round<double, uint64_t, 52, true>(Value));
    const auto Root = C.Call("sqrt", {}, V);
    REQUIRE(Root.Z == (Value <= 0x7FF0000000000000));
    if (Root.Z) {
      CHECK(Root.V0 == V128 {std::bit_cast<uint64_t>(std::sqrt(std::bit_cast<double>(Value)))});
    }
  }
}

TEST_CASE("NativeLeaf - the thread's ID and last error") {
  Caller C;
  CHECK(C.Call("GetCurrentThreadId").X8 == THREAD_ID);
  CHECK(C.Call("GetLastError").X8 == LAST_ERROR);
}

TEST_CASE("NativeLeaf - memmove and memset at every alignment and distance, up against a page that isn't there") {
  Caller C;
  uint8_t* const Memory = Map(6 * PAGE);
  REQUIRE(mprotect(Memory + 2 * PAGE, PAGE, PROT_NONE) == 0);
  REQUIRE(mprotect(Memory + 5 * PAGE, PAGE, PROT_NONE) == 0);
  std::mt19937_64 Random(2);
  std::vector<uint8_t> Expected(2 * PAGE), Source(2 * PAGE);
  const auto Fill = [&](uint8_t* To) {
    for (size_t i = 0; i < 2 * PAGE; ++i) {
      To[i] = static_cast<uint8_t>(Random());
    }
  };
  Fill(Source.data());

  std::vector<size_t> Sizes;
  for (size_t Size = 0; Size <= 300; ++Size) {
    Sizes.push_back(Size);
  }
  Sizes.insert(Sizes.end(), {511, 512, 513, 1000, 4095, 4096, 5000});

  uint8_t* const Low = Memory;
  uint8_t* const High = Memory + 3 * PAGE;
  for (const size_t Size : Sizes) {
    for (const size_t FromEnd : {0, 1, 7, 16, 33}) {
      CAPTURE(Size, FromEnd);
      uint8_t* const To = High + 2 * PAGE - Size - FromEnd;
      uint8_t* const From = Low + 2 * PAGE - Size - Random() % 17;
      memcpy(Low, Source.data(), 2 * PAGE);
      memset(High, 0xCC, 2 * PAGE);
      std::ranges::fill(Expected, 0xCC);
      memcpy(Expected.data() + (To - High), From, Size);
      const auto R = C.Call("memmove", {Arg(To), Arg(From), Size});
      CHECK(!R.Fault);
      CHECK(R.Z);
      CHECK(R.X8 == Arg(To));
      CHECK(memcmp(High, Expected.data(), 2 * PAGE) == 0);

      memset(Expected.data() + (To - High), 0x5E, Size);
      // Only the low byte of the value counts
      const auto S = C.Call("memset", {Arg(To), 0xFFFF'FFFF'1234'565E, Size});
      CHECK(!S.Fault);
      CHECK(S.X8 == Arg(To));
      CHECK(memcmp(High, Expected.data(), 2 * PAGE) == 0);
    }
  }

  // Overlaps in both directions, on one page and over a boundary
  for (const size_t Size : {1, 2, 3, 4, 7, 8, 15, 16, 17, 31, 32, 33, 63, 64, 65, 100, 128, 129, 200}) {
    for (int64_t Distance = -static_cast<int64_t>(Size) - 1; Distance <= static_cast<int64_t>(Size) + 1; ++Distance) {
      for (const size_t At : {size_t {1000}, PAGE - Size, PAGE - Size / 2}) {
        CAPTURE(Size, Distance, At);
        memcpy(Low, Source.data(), 2 * PAGE);
        std::ranges::copy(Source, Expected.begin());
        const bool Overlaps = std::abs(Distance) < static_cast<int64_t>(Size);
        const bool Done = !Overlaps || (Size <= 128 && At % PAGE + Size <= PAGE);
        const auto R = C.Call("memmove", {Arg(Low + At), Arg(Low + At + Distance), Size});
        CHECK(R.Z == Done);
        if (Done) {
          memmove(Expected.data() + At, Expected.data() + At + Distance, Size);
          CHECK(R.X8 == Arg(Low + At));
        }
        CHECK(memcmp(Low, Expected.data(), 2 * PAGE) == 0);
      }
    }
  }
  munmap(Memory, 6 * PAGE);
}

TEST_CASE("NativeLeaf - memcmp and strcmp") {
  Caller C;
  uint8_t* const A = Map(3 * PAGE);
  uint8_t* const B = Map(3 * PAGE);
  REQUIRE(mprotect(A + 2 * PAGE, PAGE, PROT_NONE) == 0);
  REQUIRE(mprotect(B + 2 * PAGE, PAGE, PROT_NONE) == 0);
  std::mt19937_64 Random(3);

  for (int i = 0; i < 6000; ++i) {
    const size_t Size = Random() % (i % 3 ? 40 : 300);
    // Often up against the page that isn't there, or over a page boundary
    const auto Place = [&](uint8_t* Memory) {
      const size_t Start = Random() % 3;
      return Memory + (Start == 0 ? 2 * PAGE - Size - 1 : Start == 1 ? PAGE - Random() % (Size + 1) : Random() % 64);
    };
    uint8_t* const Left = Place(A);
    uint8_t* const Right = Place(B);
    for (size_t j = 0; j < Size; ++j) {
      Left[j] = Right[j] = static_cast<uint8_t>(Random() | 1);
    }
    if (Size && i % 4) {
      Right[Random() % Size] = static_cast<uint8_t>(Random() | 1);
    }
    Left[Size] = static_cast<uint8_t>(i & 8 ? 0 : Random());
    Right[Size] = 0;
    CAPTURE(Size, Left, Right);

    const auto Sign = [](int Order) { return static_cast<uint32_t>((Order > 0) - (Order < 0)); };
    const auto R = C.Call("memcmp", {Arg(Left), Arg(Right), Size});
    CHECK(!R.Fault);
    CHECK(R.Z == (Size < 8 || (Arg(Left) % PAGE <= PAGE - 8 && Arg(Right) % PAGE <= PAGE - 8)));
    if (R.Z) {
      CHECK(R.X8 == Sign(memcmp(Left, Right, Size)));
    }

    // The first string has its end too, but maybe not where the second one has
    if (Left[Size]) {
      if (Left + Size + 1 == A + 2 * PAGE) {
        continue;
      }
      Left[Size + 1] = 0;
    }
    const auto S = C.Call("strcmp", {Arg(Left), Arg(Right)});
    CHECK(!S.Fault);
    CHECK(S.X8 == Sign(strcmp(reinterpret_cast<char*>(Left), reinterpret_cast<char*>(Right))));
  }

  // The second buffer ends after the byte that differs, which is as far as the function reads
  memset(A, 'a', PAGE);
  memset(B + 2 * PAGE - 20, 'a', 20);
  B[2 * PAGE - 1] = 'b';
  for (size_t Offset = 0; Offset < 8; ++Offset) {
    CAPTURE(Offset);
    const auto R = C.Call("memcmp", {Arg(A + Offset), Arg(B + 2 * PAGE - 20), 23 + Offset % 2});
    // Where the first buffer is aligned both load the same 8 bytes, and those reach into the page that isn't there
    if (!R.Fault) {
      CHECK(R.X8 == 0xFFFFFFFF);
    }
    CHECK(R.Fault.has_value() == ((20 - (8 - Offset)) % 8 != 0 && 23 + Offset % 2 - (8 - Offset) - (20 - (8 - Offset)) / 8 * 8 >= 8));
  }
  munmap(A, 3 * PAGE);
  munmap(B, 3 * PAGE);
}

namespace {
// What Wine's functions return, in any locale, or nothing where a character that isn't ASCII comes up
template<typename Char>
std::optional<uint32_t> CompareNoCase(const uint8_t* A, const uint8_t* B) {
  const auto Load = [](const uint8_t* From) {
    Char Value;
    memcpy(&Value, From, sizeof(Value));
    return static_cast<uint32_t>(Value);
  };
  const auto Lower = [](uint32_t C) { return C >= 'A' && C <= 'Z' ? C + 0x20 : C; };
  for (;; A += sizeof(Char), B += sizeof(Char)) {
    const uint32_t C = Load(A), D = Load(B);
    if (C >= 0x80 || D >= 0x80) {
      return std::nullopt;
    }
    if (!C || Lower(C) != Lower(D)) {
      return Lower(C) - Lower(D);
    }
  }
}

template<typename Char>
void TestCompareNoCase(std::string_view Name) {
  CAPTURE(Name);
  Caller C;
  uint8_t* const A = Map(3 * PAGE);
  uint8_t* const B = Map(3 * PAGE);
  REQUIRE(mprotect(A + 2 * PAGE, PAGE, PROT_NONE) == 0);
  REQUIRE(mprotect(B + 2 * PAGE, PAGE, PROT_NONE) == 0);
  const auto Put = [](uint8_t* String, size_t At, uint32_t Value) {
    const auto Narrowed = static_cast<Char>(Value);
    memcpy(String + At * sizeof(Char), &Narrowed, sizeof(Narrowed));
  };
  const auto Check = [&](const uint8_t* Left, const uint8_t* Right) {
    const auto Expected = CompareNoCase<Char>(Left, Right);
    const auto R = C.Call(Name, {Arg(Left), Arg(Right)});
    CHECK(!R.Fault);
    CHECK(R.Z == Expected.has_value());
    if (Expected && R.Z) {
      CHECK(R.X8 == *Expected);
    }
    return Expected;
  };
  std::mt19937_64 Random(6);

  // Every character of the first 384 against those that could pass for it, by 16 bytes and by one character. 0x141 and
  // 0x161 have the low bytes of A and a, and 0x130, 0x131 and 0x212A are an i or a k to some case tables.
  memset(A, 0xFF, 2 * PAGE);
  memset(B, 0xFF, 2 * PAGE);
  for (const size_t At : {PAGE, 2 * PAGE - 3 * sizeof(Char)}) {
    Put(A + At, 0, 'q');
    Put(B + At, 0, 'Q');
    Put(A + At, 2, 0);
    Put(B + At, 2, 0);
    for (uint32_t First = 0; First < 0x180; ++First) {
      for (const uint32_t Second : {First, First ^ 0x20, First + 1, First - 1, First ^ 0x80, First ^ 0x100, 0u, uint32_t {'i'}, uint32_t {'K'}, 0x130u, 0x131u, 0x212Au}) {
        CAPTURE(At, First, Second);
        Put(A + At, 1, First);
        Put(B + At, 1, Second);
        Check(A + At, B + At);
        Check(B + At, A + At);
      }
    }
  }

  size_t Equal = 0, Different = 0, Refused = 0;
  for (int i = 0; i < 6000; ++i) {
    const size_t Length = Random() % (i % 3 ? 24 : 200);
    const size_t Size = (Length + 1) * sizeof(Char);
    // Up against the page that isn't there, over a page boundary, or anywhere, odd addresses included
    const auto Place = [&](uint8_t* Memory) {
      const size_t Start = Random() % 3;
      return Memory + (Start == 0 ? 2 * PAGE - Size : Start == 1 ? PAGE - Random() % (Size + 1) : Random() % 64);
    };
    memset(A, 0xFF, 2 * PAGE);
    memset(B, 0xFF, 2 * PAGE);
    uint8_t* const Left = Place(A);
    uint8_t* const Right = Place(B);
    for (size_t j = 0; j < Length; ++j) {
      const uint32_t Value = 1 + Random() % 0x7F;
      const bool Letter = (Value | 0x20) >= 'a' && (Value | 0x20) <= 'z';
      Put(Left, j, Value);
      Put(Right, j, Letter && Random() % 2 ? Value ^ 0x20 : Value);
    }
    Put(Left, Length, 0);
    Put(Right, Length, 0);
    if (Length && i % 4) {
      // Another character, the end, or one that isn't ASCII, in either string
      constexpr uint32_t Others[] = {'@', '[', '`', '{', 'a', 'Z', 0, 0x7F, 0x80, 0xC4, 0xFF};
      Put(Random() % 2 ? Left : Right, Random() % Length, Others[Random() % std::size(Others)]);
    }
    CAPTURE(Length, Left, Right);
    const auto Expected = Check(Left, Right);
    ++(!Expected ? Refused : *Expected ? Different : Equal);
  }
  CHECK(Equal > 500);
  CHECK(Different > 500);
  CHECK(Refused > 500);

  // The function reports these as an error, before it reads
  CHECK_FALSE(C.Call(Name, {0, Arg(A)}).Z);
  CHECK_FALSE(C.Call(Name, {Arg(A), 0}).Z);
  munmap(A, 3 * PAGE);
  munmap(B, 3 * PAGE);
}
} // namespace

TEST_CASE("NativeLeaf - wcsicmp and stricmp fold ASCII and leave the rest to the function") {
  TestCompareNoCase<char16_t>("wcsicmp");
  TestCompareNoCase<uint8_t>("stricmp");
}

namespace {
// musl's sinf and cosf as Wine has them, with the products the engine's compiler fused written as std::fma
float SineKernel(double X) {
  const double Z = X * X;
  if (X > -0x1.002aa4p-7 && X < 0x1.002aa4p-7) {
    return static_cast<float>(X * std::fma(-0x1.5555555555555p-3, Z, 1.0));
  }
  const double W = Z * Z;
  const double S = Z * X;
  const double Low = std::fma(S, std::fma(Z, 0x1.1111111111111p-7, -0x1.5555555555555p-3), X);
  return static_cast<float>(std::fma(S * W, std::fma(Z, 0x1.71de3a556c734p-19, -0x1.a01a01a01a01ap-13), Low));
}

float CosineKernel(double X) {
  const double Z = X * X;
  if (X > -0x1.002p-7 && X < 0x1.002p-7) {
    return static_cast<float>(std::fma(-0.5, Z, 1.0));
  }
  double R = -0x1.27e4fb7789f5cp-22;
  for (const double Term : {0x1.a01a01a01a01ap-16, -0x1.6c16c16c16c17p-10, 0x1.5555555555555p-5, -0.5, 1.0}) {
    R = std::fma(Z, R, Term);
  }
  return static_cast<float>(R);
}

// Nothing where musl needs its table of pi's digits, and for an infinity and a NaN
std::optional<float> Trigonometric(float Value, bool Cosine) {
  constexpr double HalfPi = 0x1.921fb54442d18p0;
  const uint32_t Magnitude = std::bit_cast<uint32_t>(Value) & 0x7FFFFFFF;
  const double X = Value;
  double Y = X;
  int Quadrant = 0;
  if (Magnitude < 0x39800000) {
    return Cosine ? 1.0f : Value;
  } else if (Magnitude > 0x4DC90FDA) {
    return std::nullopt;
  } else if (Magnitude > 0x40E231D5) {
    // In the default rounding mode N is never one off, as musl checks for the others
    const double N = std::fma(X, 0x1.45f306dc9c883p-1, 0x1.8p52) - 0x1.8p52;
    Y = std::fma(-0x1.110b4611a6263p-26, N, std::fma(-0x1.921fb5p0, N, X));
    Quadrant = static_cast<int>(N);
  } else if (Magnitude > 0x3F490FDA) {
    const int Count = 1 + (Magnitude > 0x4016CBE3) + (Magnitude > 0x407B53D1) + (Magnitude > 0x40AFEDDF);
    Quadrant = Value < 0 ? -Count : Count;
    Y = X - Quadrant * HalfPi;
  }
  switch ((Quadrant + Cosine) & 3) {
  case 0: return SineKernel(Y);
  case 1: return CosineKernel(Y);
  case 2: return SineKernel(-Y);
  default: return -CosineKernel(Y);
  }
}
} // namespace

TEST_CASE("NativeLeaf - sinf and cosf have the bits of the engine's fused code") {
  Caller C;
  std::vector<uint32_t> Values(std::begin(FloatCases), std::end(FloatCases));
  // Around each limit: 2^-12, the kernels' short ends, the multiples of pi/4 and the last one without the table
  for (const uint32_t Limit : {0x39800000u, 0x3C001000u, 0x3C001552u, 0x3F490FDAu, 0x4016CBE3u, 0x407B53D1u, 0x40AFEDDFu, 0x40E231D5u, 0x4DC90FDAu}) {
    for (uint32_t i = 0; i < 9; ++i) {
      Values.push_back(Limit - 4 + i);
    }
  }
  for (int i = 1; i < 4000; ++i) {
    const auto Near = std::bit_cast<uint32_t>(static_cast<float>(i * 0x1.921fb54442d18p-1));
    Values.insert(Values.end(), {Near - 1, Near, Near + 1});
  }
  std::mt19937_64 Random(7);
  for (int i = 0; i < 30000; ++i) {
    Values.push_back(0x39000000 + Random() % (0x4E000000 - 0x39000000));
  }

  for (const uint32_t Magnitude : Values) {
    for (const uint32_t Bits : {Magnitude, Magnitude ^ 0x80000000}) {
      const float Value = std::bit_cast<float>(Bits);
      for (const bool Cosine : {false, true}) {
        CAPTURE(Bits, Cosine);
        const auto Expected = Trigonometric(Value, Cosine);
        const auto R = C.Call(Cosine ? "cosf" : "sinf", {}, {V128 {Bits}});
        REQUIRE(R.Z == Expected.has_value());
        if (R.Z) {
          REQUIRE(R.V0 == V128 {std::bit_cast<uint32_t>(*Expected)});
          // The reference itself is right to a unit in the last place
          const double True = Cosine ? std::cos(static_cast<double>(Value)) : std::sin(static_cast<double>(Value));
          REQUIRE(std::abs(*Expected - True) <= std::ldexp(1.0, std::ilogb(std::max(std::abs(*Expected), 0x1p-126f)) - 23));
        }
      }
    }
  }
}

TEST_CASE("NativeLeaf - the matrix functions round as the engine's fused code does") {
  Caller C;
  uint8_t* const Memory = Map(2 * PAGE);
  using Matrix = std::array<std::array<float, 4>, 4>;
  std::mt19937_64 Random(4);
  bool FusedMatters = false;

  for (int i = 0; i < 3000; ++i) {
    alignas(16) Matrix M1, M2;
    std::array<float, 3> Vector;
    const auto Value = [&]() -> float {
      if (i % 5 == 0) {
        return std::bit_cast<float>(FloatCases[Random() % 27]); // No NaN, whose payload the host's std::fma decides
      }
      return std::ldexp(static_cast<float>(static_cast<int32_t>(Random())), static_cast<int>(Random() % 12) - 36);
    };
    for (auto* M : {&M1, &M2}) {
      for (auto& Row : *M) {
        std::ranges::generate(Row, Value);
      }
    }
    std::ranges::generate(Vector, Value);

    const auto Same = [](float A, float B) { return (std::isnan(A) && std::isnan(B)) || std::bit_cast<uint32_t>(A) == std::bit_cast<uint32_t>(B); };
    Matrix Product;
    for (int r = 0; r < 4; ++r) {
      for (int c = 0; c < 4; ++c) {
        float Sum = M1[r][1] * M2[1][c];
        for (const int k : {0, 2, 3}) {
          Sum = std::fma(M1[r][k], M2[k][c], Sum);
        }
        Product[r][c] = Sum;
        volatile float Unfused = M1[r][0] * M2[0][c];
        for (const int k : {1, 2, 3}) {
          volatile float Term = M1[r][k] * M2[k][c];
          Unfused = Unfused + Term;
        }
        FusedMatters |= !Same(Sum, Unfused);
      }
    }
    std::array<float, 4> Columns;
    for (int c = 0; c < 4; ++c) {
      Columns[c] = std::fma(M2[2][c], Vector[2], std::fma(M2[0][c], Vector[0], M2[1][c] * Vector[1])) + M2[3][c];
    }

    // The output apart, or over an input
    float* const Out = i % 3 == 0 ? reinterpret_cast<float*>(Memory + 64) : i % 3 == 1 ? &M1[0][0] : &M2[0][0];
    const bool OnePage = Arg(Out) % PAGE <= PAGE - 64;
    const auto R = C.Call("D3DXMatrixMultiply", {Arg(Out), Arg(&M1), Arg(&M2)});
    CHECK(R.Z == OnePage);
    if (R.Z) {
      CHECK(R.X8 == Arg(Out));
      Matrix Got;
      memcpy(&Got, Out, sizeof(Got));
      bool AllSame = true;
      for (int j = 0; j < 16; ++j) {
        AllSame &= Same(Got[j / 4][j % 4], Product[j / 4][j % 4]);
      }
      CHECK(AllSame);
    }

    if (Out != &M2[0][0]) {
      std::array<float, 4> Point {Vector[0], Vector[1], Vector[2], 42.0f};
      const bool PointOnePage = Arg(&Point) % PAGE <= PAGE - 12;
      const auto T = C.Call("D3DXVec3TransformCoord", {Arg(&Point), Arg(&Point), Arg(&M2)});
      CHECK(T.Z == PointOnePage);
      if (T.Z) {
        CHECK(T.X8 == Arg(&Point));
        CHECK((Same(Point[0], Columns[0] / Columns[3]) && Same(Point[1], Columns[1] / Columns[3]) && Same(Point[2], Columns[2] / Columns[3])));
        CHECK(Point[3] == 42.0f);
      }
    }
  }
  CHECK(FusedMatters);

  // An output over a page boundary is refused, one up against it isn't
  auto* const Boundary = Memory + PAGE;
  CHECK(C.Call("D3DXMatrixMultiply", {Arg(Boundary - 64), Arg(Memory), Arg(Memory)}).Z);
  CHECK_FALSE(C.Call("D3DXMatrixMultiply", {Arg(Boundary - 60), Arg(Memory), Arg(Memory)}).Z);
  CHECK(C.Call("D3DXVec3TransformCoord", {Arg(Boundary - 12), Arg(Memory), Arg(Memory)}).Z);
  CHECK_FALSE(C.Call("D3DXVec3TransformCoord", {Arg(Boundary - 8), Arg(Memory), Arg(Memory)}).Z);

  // Of two NaNs the first operand's stays: m1's in the matrix product, m's in the transform
  auto* const M1 = reinterpret_cast<uint32_t*>(Memory);
  auto* const M2 = reinterpret_cast<uint32_t*>(Memory + 64);
  auto* const Out = reinterpret_cast<uint32_t*>(Memory + 128);
  for (int k = 0; k < 4; ++k) {
    std::fill_n(M1, 16, 0x3F800000);
    std::fill_n(M2, 16, 0x3F800000);
    M1[k] = 0x7FC00011;
    M2[4 * k] = 0x7FC00022;
    C.Call("D3DXMatrixMultiply", {Arg(Out), Arg(M1), Arg(M2)});
    CHECK(Out[0] == 0x7FC00011);
    if (k < 3) {
      C.Call("D3DXVec3TransformCoord", {Arg(Out), Arg(M1), Arg(M2)});
      CHECK(Out[0] == 0x7FC00022);
    }
  }
  munmap(Memory, 2 * PAGE);
}

TEST_CASE("NativeLeaf - critical sections: free, recursive, contested, waited for") {
  Caller C;
  constexpr uint64_t OTHER = THREAD_ID + 4;
  struct Case {
    const char* Name;
    CriticalSection Before;
    std::optional<CriticalSection> Entered, Left;
  };
  const Case Cases[] = {
    {"free", {}, CriticalSection {.LockCount = 0, .RecursionCount = 1, .OwningThread = THREAD_ID}, std::nullopt},
    {"held once",
     {.LockCount = 0, .RecursionCount = 1, .OwningThread = THREAD_ID},
     CriticalSection {.LockCount = 1, .RecursionCount = 2, .OwningThread = THREAD_ID},
     CriticalSection {}},
    {"held three times",
     {.LockCount = 2, .RecursionCount = 3, .OwningThread = THREAD_ID},
     CriticalSection {.LockCount = 3, .RecursionCount = 4, .OwningThread = THREAD_ID},
     CriticalSection {.LockCount = 1, .RecursionCount = 2, .OwningThread = THREAD_ID}},
    {"held with a waiter",
     {.LockCount = 1, .RecursionCount = 1, .OwningThread = THREAD_ID},
     CriticalSection {.LockCount = 2, .RecursionCount = 2, .OwningThread = THREAD_ID},
     std::nullopt},
    // Leaving doesn't check the owner, as the function doesn't
    {"another thread's",
     {.LockCount = 0, .RecursionCount = 1, .OwningThread = OTHER},
     std::nullopt,
     CriticalSection {}},
    {"another thread's with a waiter", {.LockCount = 1, .RecursionCount = 1, .OwningThread = OTHER}, std::nullopt, std::nullopt},
  };
  for (const auto& [Name, Before, Entered, Left] : Cases) {
    CAPTURE(Name);
    for (const bool Enter : {true, false}) {
      CAPTURE(Enter);
      alignas(64) CriticalSection Section = Before;
      const auto& Expected = Enter ? Entered : Left;
      const auto R = C.Call(Enter ? "EnterCriticalSection" : "LeaveCriticalSection", {Arg(&Section)});
      CHECK(R.Z == Expected.has_value());
      CHECK(Section == Expected.value_or(Before));
      if (R.Z) {
        CHECK(R.X8 == 0);
      }
    }
  }

  // Another thread starts to wait after the body has seen that none does
  alignas(64) CriticalSection Raced {.LockCount = 0, .RecursionCount = 1, .OwningThread = THREAD_ID};
  C.BeforeCASAL([&] { Raced.LockCount = 1; });
  CHECK_FALSE(C.Call("LeaveCriticalSection", {Arg(&Raced)}).Z);
  CHECK(Raced == CriticalSection {.LockCount = 1, .RecursionCount = 1, .OwningThread = THREAD_ID});

  // Not aligned, or with its fields on two pages
  uint8_t* const Memory = Map(2 * PAGE);
  const CriticalSection Free;
  for (const auto& [Offset, Done] :
       std::initializer_list<std::pair<size_t, bool>> {{4, false}, {PAGE - 0x18, true}, {PAGE - 0x10, false}, {PAGE - 0x8, false}, {PAGE, true}}) {
    CAPTURE(Offset);
    memcpy(Memory + Offset, &Free, sizeof(Free));
    CHECK(C.Call("EnterCriticalSection", {Arg(Memory + Offset)}).Z == Done);
    if (!Done) {
      CHECK(memcmp(Memory + Offset, &Free, sizeof(Free)) == 0);
      CHECK_FALSE(C.Call("LeaveCriticalSection", {Arg(Memory + Offset)}).Z);
    }
  }
  munmap(Memory, 2 * PAGE);
}

TEST_CASE("NativeLeaf - a call that faulted can run again") {
  Caller C;
  uint8_t* const Memory = Map(4 * PAGE);
  const auto Protect = [&](int Page, int Prot) { REQUIRE(mprotect(Memory + Page * PAGE, PAGE, Prot) == 0); };
  for (size_t i = 0; i < 2 * PAGE; ++i) {
    Memory[i] = static_cast<uint8_t>(i * 7 + (i >> 8));
  }
  uint8_t* const To = Memory + 3 * PAGE - 40;

  // The fault address is in the page, and the caller's checks hold for the arguments. Then the page comes back.
  const auto Twice = [&](int Page, std::string_view Name, std::array<uint64_t, 4> X) {
    Protect(Page, PROT_NONE);
    const auto Faulted = C.Call(Name, X);
    REQUIRE(Faulted.Fault);
    CHECK(*Faulted.Fault / PAGE == Arg(Memory) / PAGE + Page);
    Protect(Page, PROT_READ | PROT_WRITE);
    const auto Again = C.Call(Name, X);
    CHECK(!Again.Fault);
    return Again;
  };

  for (const size_t Size : {41, 64, 100, 128, 129, 300, 2000}) {
    CAPTURE(Size);
    memset(Memory + 2 * PAGE, 0, 2 * PAGE);
    CHECK(Twice(3, "memmove", {Arg(To), Arg(Memory + 5), Size}).Z);
    CHECK(memcmp(To, Memory + 5, Size) == 0);
    memset(Memory + 2 * PAGE, 0, 2 * PAGE);
    CHECK(Twice(1, "memmove", {Arg(To), Arg(Memory + PAGE - 3), Size}).Z);
    CHECK(memcmp(To, Memory + PAGE - 3, Size) == 0);
    Twice(3, "memset", {Arg(To), 0x77, Size});
    CHECK(std::all_of(To, To + Size, [](uint8_t Byte) { return Byte == 0x77; }));
    memcpy(To, Memory + 5, Size);
    CHECK(Twice(3, "memcmp", {Arg(To), Arg(Memory + 5), Size}).X8 == 0);
  }
  memset(Memory, 'a', PAGE);
  Memory[60] = 0;
  memcpy(To, Memory, 61);
  CHECK(Twice(3, "strcmp", {Arg(To), Arg(Memory)}).X8 == 0);
  CHECK(Twice(3, "stricmp", {Arg(To), Arg(Memory)}).X8 == 0);
  CHECK(Twice(3, "stricmp", {Arg(Memory), Arg(To)}).X8 == 0);
  for (size_t i = 0; i < 61; ++i) {
    Memory[2 * i] = i < 60 ? 'A' : 0;
    To[2 * i] = i < 60 ? 'a' : 0;
    Memory[2 * i + 1] = To[2 * i + 1] = 0;
  }
  CHECK(Twice(3, "wcsicmp", {Arg(To), Arg(Memory)}).X8 == 0);
  CHECK(Twice(3, "wcsicmp", {Arg(Memory), Arg(To)}).X8 == 0);
  CHECK(Twice(3, "D3DXMatrixMultiply", {Arg(Memory), Arg(To), Arg(Memory + 64)}).Z);
  CHECK(Twice(3, "D3DXMatrixMultiply", {Arg(Memory + 3 * PAGE), Arg(Memory), Arg(Memory + 64)}).Z);
  CHECK(Twice(3, "D3DXVec3TransformCoord", {Arg(Memory), Arg(Memory), Arg(To)}).Z);
  const CriticalSection Free;
  memcpy(Memory + 3 * PAGE, &Free, sizeof(Free));
  CHECK(Twice(3, "EnterCriticalSection", {Arg(Memory + 3 * PAGE)}).Z);
  CHECK(Twice(3, "LeaveCriticalSection", {Arg(Memory + 3 * PAGE)}).Z);
  CHECK(memcmp(Memory + 3 * PAGE, &Free, sizeof(Free)) == 0);
  munmap(Memory, 4 * PAGE);
}

namespace {
// The guest: a program with import slots and stubs, and a DLL whose exports start with an ARM64EC fast-forward sequence.
// What would be the native function behind one is x86 code here, which counts its calls and returns ORDINARY. It goes back
// without a ret, as a native one pops no entry of the call-return stack for a return the caller's unit has no code for.
constexpr uint64_t SLOTS = 0 * PAGE;
constexpr uint64_t TEXT = 1 * PAGE;
constexpr uint64_t STUBS = 2 * PAGE;
constexpr uint64_t DLL = 3 * PAGE;
constexpr uint64_t DLL_NT = DLL + 0x80;
constexpr uint64_t DLL_EXPORTS = 4 * PAGE;
constexpr uint64_t DLL_SLOTS = 5 * PAGE;
constexpr uint64_t DLL_ENTRIES = 6 * PAGE;
constexpr uint64_t DLL_FUNCTIONS = 7 * PAGE;
constexpr uint64_t IMAGE_SIZE = 9 * PAGE;
constexpr uint64_t COUNTER = IMAGE_SIZE;
constexpr uint64_t DATA = IMAGE_SIZE + 1 * PAGE;
constexpr uint64_t MISSING = IMAGE_SIZE + 3 * PAGE;
constexpr uint64_t MAPPED_SIZE = IMAGE_SIZE + 4 * PAGE;

constexpr uint64_t CALLBACK_RETURN = TEXT + 0xF00;
constexpr uint32_t ORDINARY = 0x0D;
constexpr uint32_t FUNCTION_SIZE = 32;
// floorf's has more code on the next page
constexpr uint64_t DLL_REST = DLL_FUNCTIONS + PAGE + 0x100;
constexpr uint32_t REST_SIZE = 20;

using Options = std::vector<std::pair<FEXCore::Config::ConfigOption, const char*>>;
using namespace FEXCore::Config;
const Options On {{CONFIG_NATIVELEAFCALLS, "1"}, {CONFIG_TRUSTREADONLYDATA, "1"}, {CONFIG_ABIFLAGS, "2"}};

enum class Via { Slot, Stub, StubRex, Forward };

class Guest final : public FEXCore::HLE::SyscallHandler {
public:
  explicit Guest(const Options& Set, bool AFP = false, bool Atomics = true) {
    Image = Map(MAPPED_SIZE);
    BuildImage();

    Initialize();
    FEXCore::Config::Set(CONFIG_IS64BIT_MODE, "1");
    FEXCore::Config::Set(CONFIG_MULTIBLOCK, "1");
    FEXCore::Config::Set(CONFIG_MAXINST, "500");
    EnableSimulatorRuntimeCalls();
    for (const auto& [Option, Value] : Set) {
      FEXCore::Config::Set(Option, Value);
    }

    FEXCore::HostFeatures Features {};
    Features.DCacheLineLog2 = 4;
    Features.SupportsAtomics = Atomics;
    Features.SupportsAFP = AFP;
    Features.ProcessFeatures.Is64BitMode = true;
    CTX = FEXCore::Context::Context::CreateNewContext(Features);
    CTX->SetSyscallHandler(this);
    CTX->SetSignalDelegator(&Signal);
    REQUIRE(CTX->InitCore());
    CTX->SetABIFlagsRange(Address(TEXT), Address(TEXT + PAGE));
    Thread = CTX->CreateThread(nullptr);
    REQUIRE(Thread != nullptr);
    Init64BitGDT(State(), Gdt);
    constexpr auto CallRetSize = FEXCore::Core::InternalThreadState::CALLRET_STACK_SIZE;
    Thread->CallRetStackBase = mmap(nullptr, CallRetSize, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    REQUIRE(Thread->CallRetStackBase != MAP_FAILED);
    Thread->CurrentFrame->Pointers.ThunkCallbackRet = Address(CALLBACK_RETURN);

    FakeNT::Memory = {.Base = Address(0), .Size = IMAGE_SIZE};
    for (uint64_t Page = 0; Page < IMAGE_SIZE; Page += PAGE) {
      FakeNT::Memory.Protect[Address(Page)] = IsCode(Page) ? PAGE_EXECUTE_READ : PAGE_READONLY;
    }
    Threads = {{1, Thread}};
    Tracker.emplace(*CTX, Threads);
    Leaves.emplace(Known);
    Leaves->HandleImageMap("LEAF.dll", Address(DLL));
    EmitShims();
  }

  ~Guest() override {
    void* const CallRetStack = Thread->CallRetStackBase;
    Tracker.reset();
    CTX->DestroyThread(Thread);
    CTX.reset();
    FEXCore::Config::Shutdown();
    munmap(CallRetStack, FEXCore::Core::InternalThreadState::CALLRET_STACK_SIZE);
    munmap(Image, MAPPED_SIZE);
  }

  static bool IsCode(uint64_t Offset) {
    const uint64_t Page = Offset & FEXCore::Utils::FEX_PAGE_MASK;
    return Page == TEXT || Page == STUBS || (Page >= DLL_ENTRIES && Page < IMAGE_SIZE);
  }

  void HandleSyscall(FEXCore::Core::CpuStateFrame*) override {}
  std::optional<FEXCore::ExecutableFileSectionInfo> LookupExecutableFileSection(FEXCore::Core::InternalThreadState*, uint64_t) override {
    return std::nullopt;
  }
  FEXCore::HLE::ExecutableRangeInfo QueryGuestExecutableRange(FEXCore::Core::InternalThreadState*, uint64_t GuestAddr) override {
    const uint64_t Page = GuestAddr & FEXCore::Utils::FEX_PAGE_MASK;
    if (GuestAddr - Address(0) >= IMAGE_SIZE || !IsCode(GuestAddr - Address(0))) {
      return {};
    }
    if (ChangeInQuery && ChangeInQuery->first == Page - Address(0)) {
      std::exchange(ChangeInQuery, std::nullopt)->second();
    }
    return {Page, PAGE, WritablePage == Page - Address(0), ValidatedPage == Page - Address(0)};
  }
  bool TrackReadOnlyData(FEXCore::Core::InternalThreadState*, uint64_t GuestAddr) override {
    return Tracker->TrackReadOnlyData(GuestAddr);
  }
  std::optional<FEXCore::HLE::NativeLeaf>
  FindNativeLeaf(FEXCore::Core::InternalThreadState*, uint64_t Function, fextl::set<uint64_t>& CodePages) override {
    auto Leaf = Leaves->Find(*this, Thread, Function, CodePages);
    if (Leaf) {
      Leaf->Address = Shims.at(Leaf->Address);
    }
    return Leaf;
  }

  uint64_t Address(uint64_t Offset) const {
    return Arg(Image) + Offset;
  }
  FEXCore::Core::CPUState& State() {
    return Thread->CurrentFrame->State;
  }
  uint64_t& Reg(int Index) {
    return State().gregs[Index];
  }
  template<typename T>
  void Put(uint64_t Offset, T Value) {
    memcpy(Image + Offset, &Value, sizeof(Value));
  }
  template<typename T>
  T Get(uint64_t Offset) const {
    T Value;
    memcpy(&Value, Image + Offset, sizeof(Value));
    return Value;
  }
  void PutCode(uint64_t Offset, std::initializer_list<uint8_t> Code) {
    memcpy(Image + Offset, Code.begin(), Code.size());
  }

  static size_t Index(std::string_view Name) {
    for (size_t i = 0; i < Names.size(); ++i) {
      if (Names[i] == Name) {
        return i;
      }
    }
    FAIL("no function " << Name);
    return 0;
  }

  // A function that puts 1 in r12, makes the call and adds 2 to r12: at Offset + CALL_AT and Offset + CallEnd(How)
  static constexpr uint64_t CALL_AT = 12;
  static uint64_t CallEnd(Via How) {
    return CALL_AT + (How == Via::Slot ? 6 : 5);
  }
  uint64_t PutCaller(uint64_t Offset, std::string_view Name, Via How) {
    const uint64_t Import = Index(Name);
    PutCode(Offset, {0x48, 0x83, 0xEC, 0x28,                          // sub rsp, 0x28
                     0x49, 0xC7, 0xC4, 0x01, 0x00, 0x00, 0x00, 0xF9}); // mov r12, 1; stc
    if (How == Via::Slot) {
      PutBranch(Offset + CALL_AT, {0xFF, 0x15}, SLOTS + 8 * Import);
    } else {
      const uint64_t Stub = STUBS + 32 * Import + (How == Via::StubRex ? 16 : 0);
      // A slot of its own leads to the DLL's own jump
      const uint64_t Slot = How == Via::Forward ? SLOTS + 0x400 + 8 * Import : SLOTS + 8 * Import;
      How == Via::StubRex ? PutBranch(Stub, {0x48, 0xFF, 0x25}, Slot) : PutBranch(Stub, {0xFF, 0x25}, Slot);
      PutBranch(Offset + CALL_AT, {0xE8}, Stub);
    }
    PutCode(Offset + CallEnd(How), {0x49, 0x83, 0xC4, 0x02,        // add r12, 2
                                    0x48, 0x83, 0xC4, 0x28, 0xC3}); // add rsp, 0x28; ret
    return Offset;
  }

  struct Outcome {
    uint64_t RAX;
    V128 XMM0;
    std::optional<uint64_t> Fault;
    // Whether the other registers are what they were and the code after the call ran once
    bool Kept;
    // Calls of the function itself
    uint64_t Ordinary;
  };

  Outcome Run(uint64_t Offset, std::array<uint64_t, 4> Args = {}, std::array<V128, 4> FPArgs = {}) {
    using namespace FEXCore;
    Put<uint64_t>(COUNTER, 0);
    for (int i = 0; i < 16; ++i) {
      Reg(i) = 0x7000 + i;
      State().xmm.sse.data[i][0] = 0x9000 + i;
      State().xmm.sse.data[i][1] = 0xA000 + i;
    }
    Reg(X86State::REG_RCX) = Args[0];
    Reg(X86State::REG_RDX) = Args[1];
    Reg(X86State::REG_R8) = Args[2];
    Reg(X86State::REG_R9) = Args[3];
    for (int i = 0; i < 4; ++i) {
      memcpy(State().xmm.sse.data[i], &FPArgs[i], 16);
    }
    const uint64_t RSP = Arg(Stack.data() + Stack.size() - 8) - 0x100;
    Reg(X86State::REG_RSP) = RSP;
    State().callret_sp = Arg(Thread->CallRetStackBase) + Core::InternalThreadState::CALLRET_STACK_SIZE / 4;
    Outcome Result {};
    Result.Fault = CatchFault([&] { CTX->HandleCallback(Thread, Address(Offset)); });
    Result.RAX = Reg(X86State::REG_RAX);
    memcpy(&Result.XMM0, State().xmm.sse.data[0], 16);
    Result.Ordinary = Get<uint64_t>(COUNTER);
    Result.Kept = Reg(X86State::REG_R12) == 3 && Reg(X86State::REG_RSP) == RSP;
    for (const int i : {X86State::REG_RBX, X86State::REG_RBP, X86State::REG_RSI, X86State::REG_RDI, X86State::REG_R13, X86State::REG_R14,
                        X86State::REG_R15}) {
      Result.Kept &= Reg(i) == 0x7000 + static_cast<uint64_t>(i);
    }
    for (int i = 6; i < 16; ++i) {
      Result.Kept &= State().xmm.sse.data[i][0] == 0x9000 + static_cast<uint64_t>(i) && State().xmm.sse.data[i][1] == 0xA000 + static_cast<uint64_t>(i);
    }
    return Result;
  }

  uint64_t Compile(uint64_t Offset) {
    return static_cast<FEXCore::Context::ContextImpl*>(CTX.get())->CompileBlock(Thread->CurrentFrame, Address(Offset), 0);
  }
  // Compiles the caller at Offset and gives whether it runs a leaf
  bool HasLeaf(uint64_t Offset) {
    REQUIRE(Compile(Offset) != 0);
    const auto* Info = Thread->FrontendDecoder->GetDecodedBlockInfo();
    REQUIRE(Info->EntryPoints.contains(Address(Offset)));
    return Info->NativeLeafCalls.contains(Address(Offset + CALL_AT));
  }
  bool Watches(uint64_t Offset) {
    return Thread->FrontendDecoder->GetDecodedBlockInfo()->CodePages.contains(Address(Offset) & FEXCore::Utils::FEX_PAGE_MASK);
  }
  bool HasBlock(uint64_t Offset) {
    return Thread->LookupCache->FindBlock(Thread, Address(Offset)) != 0;
  }
  void InvalidatePage(uint64_t Offset) {
    std::scoped_lock Lock(CTX->GetCodeInvalidationMutex());
    CTX->InvalidateCodeBuffersCodeRange(Address(Offset), PAGE);
    CTX->InvalidateThreadCachedCodeRange(Thread, Address(Offset), PAGE);
  }
  // This process's VirtualProtect, with the locks of NotifyMemoryProtect. Gives whether the block at Site is gone by the
  // time the system call runs.
  bool Protect(uint64_t Page, ULONG Prot, uint64_t Site) {
    const bool TakesCodeAway = Tracker->ProtectTakesCodeAway(Address(Page), PAGE, Prot);
    std::unique_lock Lock(CTX->GetCodeInvalidationMutex(), std::defer_lock);
    if (TakesCodeAway) {
      Lock.lock();
      Tracker->UntrapForProtect(Address(Page), PAGE);
    }
    const bool Dropped = !HasBlock(Site);
    FakeNT::Memory.Protect[Address(Page)] = Prot;
    Tracker->HandleMemoryProtectionNotification(Address(Page), PAGE, Prot, TakesCodeAway);
    return Dropped;
  }

  FEXCore::Context::Context& Context() {
    return *CTX;
  }
  FEXCore::Core::InternalThreadState* ThreadState() {
    return Thread;
  }

  // The host's return address of the last call into a shim
  uint64_t LastLR {};
  uint64_t WritablePage {~0ULL};
  uint64_t ValidatedPage {~0ULL};
  std::optional<std::pair<uint64_t, std::function<void()>>> ChangeInQuery;
  std::optional<FEX::Windows::InvalidationTracker> Tracker;
  std::optional<NativeLeaves> Leaves;

  // Every body, then memcpy, whose function is a jump to memmove's, then one the table has another hash for
  static inline const std::vector<std::string> Names = [] {
    std::vector<std::string> Result;
    for (const auto& [_, Name] : NativeLeaves::Bodies()) {
      Result.emplace_back(Name);
    }
    Result.insert(Result.end(), {"memcpy", "patched"});
    return Result;
  }();

private:
  void PutBranch(uint64_t Offset, std::initializer_list<uint8_t> Opcode, uint64_t Target) {
    PutCode(Offset, Opcode);
    Put(Offset + Opcode.size(), static_cast<int32_t>(Target - (Offset + Opcode.size() + 4)));
  }

  void BuildImage() {
    PutCode(CALLBACK_RETURN, {0x0F, 0x3E}); // FEX's CALLBACKRET
    Put<uint16_t>(DLL, 0x5A4D);
    Put<uint32_t>(DLL + 0x3C, DLL_NT - DLL);
    Put<uint32_t>(DLL_NT, 0x4550);
    Put<uint16_t>(DLL_NT + 0x18, 0x20B);
    Put<uint32_t>(DLL_NT + 0x50, IMAGE_SIZE - DLL);
    Put<uint32_t>(DLL_NT + 0x88, DLL_EXPORTS - DLL);
    Put<uint32_t>(DLL_NT + 0x8C, 0x800);
    const uint64_t Count = Names.size();
    Put<uint32_t>(DLL_EXPORTS + 0x18, Count);
    Put<uint32_t>(DLL_EXPORTS + 0x1C, DLL_EXPORTS + 0x100 - DLL);
    Put<uint32_t>(DLL_EXPORTS + 0x20, DLL_EXPORTS + 0x200 - DLL);
    Put<uint32_t>(DLL_EXPORTS + 0x24, DLL_EXPORTS + 0x300 - DLL);

    std::vector<std::pair<std::string, size_t>> Sorted;
    for (size_t i = 0; i < Count; ++i) {
      Sorted.emplace_back(Names[i], i);
      const uint64_t Entry = DLL_ENTRIES + 32 * i;
      const uint64_t Function = FunctionOf(i);
      PutCode(Entry, {0x48, 0x8B, 0xC4, 0x48, 0x89, 0x58, 0x20, 0x55, 0x5D});
      PutBranch(Entry + 9, {0xE9}, Function);
      if (Names[i] == "memcpy") {
        Put<uint32_t>(Function, 0x14000000U | (((FunctionOf(Index("memmove")) - Function) / 4) & 0x03FFFFFFU));
      } else {
        PutBranch(Function, {0x48, 0xFF, 0x05}, COUNTER); // inc qword [rip + COUNTER]
        PutCode(Function + 7, {0xB8});                    // mov eax, ORDINARY
        Put<uint32_t>(Function + 8, ORDINARY);
        PutCode(Function + 12, {0x48, 0x8D, 0x64, 0x24, 0x08, // lea rsp, [rsp + 8]
                                0xFF, 0x64, 0x24, 0xF8});     // jmp [rsp - 8]
        Put<uint32_t>(Function + 24, i); // Makes each one's bytes its own
      }
      Put<uint32_t>(DLL_EXPORTS + 0x100 + 4 * i, Entry - DLL);
      Put(SLOTS + 8 * i, Address(Entry));
      // The DLL's own jump to the entry, through its slot
      PutBranch(DLL_ENTRIES + 0x800 + 16 * i, {0xFF, 0x25}, DLL_SLOTS + 8 * i);
      Put(DLL_SLOTS + 8 * i, Address(Entry));
      Put(SLOTS + 0x400 + 8 * i, Address(DLL_ENTRIES + 0x800 + 16 * i));
    }
    std::ranges::sort(Sorted);
    uint64_t Text = DLL_EXPORTS + 0x380;
    for (size_t i = 0; i < Count; ++i) {
      memcpy(Image + Text, Sorted[i].first.c_str(), Sorted[i].first.size() + 1);
      Put<uint32_t>(DLL_EXPORTS + 0x200 + 4 * i, Text - DLL);
      Put<uint16_t>(DLL_EXPORTS + 0x300 + 2 * i, Sorted[i].second);
      Text += Sorted[i].first.size() + 1;
    }

    const auto Bodies = NativeLeaves::Bodies();
    memset(Image + DLL_REST, 0x5E, REST_SIZE);
    for (size_t i = 0; i < Count; ++i) {
      const size_t Body = i < Bodies.size() ? i : Index("memmove");
      const uint64_t Function = Names[i] == "memcpy" ? FunctionOf(Body) : FunctionOf(i);
      std::vector<uint8_t> Bytes(Image + Function, Image + Function + FUNCTION_SIZE);
      NativeLeaves::Export Export {"leaf.dll", Names[i], Bodies[Body].first, Caller::CanRefuse(Bodies[Body].second), FUNCTION_SIZE, {}};
      if (Names[i] == "floorf") {
        Export.Rest = {static_cast<int32_t>(DLL_REST - Function), REST_SIZE};
        Bytes.insert(Bytes.end(), Image + DLL_REST, Image + DLL_REST + REST_SIZE);
      }
      Export.Hashes = {0x1234, XXH3_64bits(Bytes.data(), Bytes.size()) + (Names[i] == "patched")};
      Known.push_back(Export);
    }
  }

  static uint64_t FunctionOf(size_t i) {
    return DLL_FUNCTIONS + 64 * i;
  }

  // For each body, code that moves the guest's registers from where this host's JIT has them to where the ARM64EC one does
  void EmitShims() {
    using namespace ARMEmitter;
    ShimCode.resize(0x400 * NativeLeaves::Bodies().size() / 4);
    Emitter Emit(reinterpret_cast<uint8_t*>(ShimCode.data()), ShimCode.size() * 4);
    constexpr uint32_t FrameSize = 0x300;
    const auto Move = [&](Register Reg, uint64_t Value) {
      Emit.movz(Size::i64Bit, Reg, Value & 0xFFFF);
      for (int Shift = 16; Shift < 64; Shift += 16) {
        Emit.movk(Size::i64Bit, Reg, (Value >> Shift) & 0xFFFF, Shift);
      }
    };
    for (const auto& [Body, Name] : NativeLeaves::Bodies()) {
      Shims[Arg(Body)] = Emit.GetCursorAddress<uint64_t>();
      Emit.sub(Size::i64Bit, Reg::rsp, Reg::rsp, FrameSize);
      for (uint32_t i = 0; i < 31; ++i) {
        Emit.str(XRegister(i), Reg::rsp, i * 8);
      }
      for (uint32_t i = 0; i < 32; ++i) {
        Emit.str(QRegister(i), Reg::rsp, 0x100 + i * 16);
      }
      Move(Reg::r0, Arg(&LastLR));
      Emit.str(XReg::x30, Reg::r0, 0);
      // rcx, rdx, r8, r9 and rax
      Emit.ldr(XReg::x0, Reg::rsp, 7 * 8);
      Emit.ldr(XReg::x1, Reg::rsp, 5 * 8);
      Emit.ldr(XReg::x2, Reg::rsp, 12 * 8);
      Emit.ldr(XReg::x3, Reg::rsp, 13 * 8);
      Emit.ldr(XReg::x8, Reg::rsp, 4 * 8);
      for (uint32_t i = 0; i < 4; ++i) {
        Emit.ldr(QRegister(i), Reg::rsp, 0x100 + (16 + i) * 16);
      }
      Move(Reg::r18, Arg(&Teb));
      Move(Reg::r17, Code().Body(Name));
      Emit.blr(Reg::r17);
      Emit.str(XReg::x8, Reg::rsp, 4 * 8);
      Emit.str(QReg::q0, Reg::rsp, 0x100 + 16 * 16);
      for (uint32_t i = 0; i < 31; ++i) {
        Emit.ldr(XRegister(i), Reg::rsp, i * 8);
      }
      for (uint32_t i = 0; i < 32; ++i) {
        Emit.ldr(QRegister(i), Reg::rsp, 0x100 + i * 16);
      }
      Emit.add(Size::i64Bit, Reg::rsp, Reg::rsp, FrameSize);
      Emit.ret();
    }
  }

  uint8_t* Image {};
  TEB Teb;
  std::vector<NativeLeaves::Export> Known;
  std::vector<uint32_t> ShimCode;
  std::unordered_map<uint64_t, uint64_t> Shims;
  alignas(PAGE) std::array<uint8_t, 0x4000> Stack {};
  DummySignalDelegator Signal;
  FEXCore::Core::CPUState::gdt_segment Gdt[32] {};
  fextl::unique_ptr<FEXCore::Context::Context> CTX;
  FEXCore::Core::InternalThreadState* Thread {};
  std::unordered_map<DWORD, FEXCore::Core::InternalThreadState*> Threads;
};
} // namespace

TEST_CASE("NativeLeafCalls - every function runs its body from the guest, and the block goes on after it") {
  const auto How = GENERATE(Via::Slot, Via::Stub, Via::StubRex, Via::Forward);
  CAPTURE(static_cast<int>(How));
  Guest G {On};
  const uint64_t Buffer = G.Address(DATA + 0x100), Source = G.Address(DATA + 0x200), Section = G.Address(DATA + 0x300);
  const auto Bits = [](auto Value) { return V128 {std::bit_cast<std::conditional_t<sizeof(Value) == 4, uint32_t, uint64_t>>(Value)}; };
  const CriticalSection Free;
  G.Put(DATA + 0x300, Free);
  memcpy(reinterpret_cast<void*>(Source), "a source of twenty-four", 24);
  const uint64_t Strings = G.Address(DATA + 0x400);
  memcpy(reinterpret_cast<void*>(Strings), "aB\0\0Ac\0\0a\0C\0\0\0\0\0A\0b\0\0", 22);

  struct Case {
    std::string_view Name;
    std::array<uint64_t, 4> X;
    std::array<V128, 4> V;
    std::optional<uint64_t> RAX;
    std::optional<uint64_t> XMM0;
  };
  const Case Cases[] = {
    {"floorf", {}, {Bits(-1.5f)}, {}, Bits(-2.0f)[0]},
    {"floor", {}, {Bits(-1.5)}, {}, Bits(-2.0)[0]},
    {"ceilf", {}, {Bits(1.5f)}, {}, Bits(2.0f)[0]},
    {"ceil", {}, {Bits(1.5)}, {}, Bits(2.0)[0]},
    {"sqrtf", {}, {Bits(9.0f)}, {}, Bits(3.0f)[0]},
    {"sqrt", {}, {Bits(9.0)}, {}, Bits(3.0)[0]},
    {"GetCurrentThreadId", {}, {}, THREAD_ID, {}},
    {"GetLastError", {}, {}, LAST_ERROR, {}},
    {"memmove", {Buffer, Source, 24}, {}, Buffer, {}},
    {"memcpy", {Buffer, Source, 24}, {}, Buffer, {}},
    {"memcmp", {Buffer, Source, 24}, {}, 0, {}},
    {"strcmp", {Buffer, Source + 1}, {}, 1, {}},
    {"memset", {Buffer, 0, 64}, {}, Buffer, {}},
    {"D3DXMatrixMultiply", {Buffer, Buffer, Buffer}, {}, Buffer, {}},
    {"D3DXVec3TransformCoord", {Buffer, Buffer, Buffer}, {}, Buffer, {}},
    {"EnterCriticalSection", {Section}, {}, 0, {}},
    {"LeaveCriticalSection", {Section}, {}, 0, {}},
    {"stricmp", {Strings, Strings + 4}, {}, 0xFFFFFFFF, {}},
    {"wcsicmp", {Strings + 8, Strings + 16}, {}, 1, {}},
    {"sinf", {}, {Bits(0x1.921fb6p0f)}, {}, Bits(1.0f)[0]},
    {"cosf", {}, {Bits(0x1.921fb6p1f)}, {}, Bits(-1.0f)[0]},
  };
  CHECK(std::size(Cases) == Guest::Names.size() - 1);
  uint64_t Site = TEXT;
  for (const auto& Case : Cases) {
    CAPTURE(Case.Name);
    G.PutCaller(Site, Case.Name, How);
    CHECK(G.HasLeaf(Site));
    const auto R = G.Run(Site, Case.X, Case.V);
    CHECK(!R.Fault);
    CHECK(R.Kept);
    CHECK(R.Ordinary == 0);
    // Nothing had to be compiled for the way back
    CHECK_FALSE(G.HasBlock(Site + Guest::CallEnd(How)));
    if (Case.RAX) {
      CHECK(R.RAX == *Case.RAX);
    }
    if (Case.XMM0) {
      CHECK(R.XMM0[0] == *Case.XMM0);
    }
    if (Case.Name == "memcpy") {
      CHECK(memcmp(reinterpret_cast<void*>(Buffer), reinterpret_cast<void*>(Source), 24) == 0);
    }
    Site += 0x40;
  }
  CHECK(G.Get<CriticalSection>(DATA + 0x300) == Free);
}

TEST_CASE("NativeLeafCalls - a leaf that refuses leaves the call to the function") {
  const auto How = GENERATE(Via::Slot, Via::Stub);
  CAPTURE(static_cast<int>(How));
  Guest G {On};
  const CriticalSection Held {.LockCount = 0, .RecursionCount = 1, .OwningThread = THREAD_ID + 4};
  const CriticalSection Waited {.LockCount = 1, .RecursionCount = 1, .OwningThread = THREAD_ID};
  G.Put(DATA + 0x100, Held);
  G.Put(DATA + 0x200, Waited);
  G.Put<uint64_t>(DATA + 0x300, 0xC400C4);
  G.Put<uint64_t>(DATA + 0x308, 0xE400E4);
  const std::tuple<std::string_view, std::array<uint64_t, 4>, V128> Cases[] = {
    {"sqrtf", {}, {std::bit_cast<uint32_t>(-1.0f)}},
    {"sqrt", {}, {std::bit_cast<uint64_t>(-1.0)}},
    {"memmove", {G.Address(DATA + 1), G.Address(DATA), 200}, {}},
    {"EnterCriticalSection", {G.Address(DATA + 0x100)}, {}},
    {"LeaveCriticalSection", {G.Address(DATA + 0x200)}, {}},
    {"stricmp", {G.Address(DATA + 0x300), G.Address(DATA + 0x308)}, {}},
    {"wcsicmp", {G.Address(DATA + 0x300), G.Address(DATA + 0x308)}, {}},
    {"wcsicmp", {0, G.Address(DATA + 0x300)}, {}},
    {"sinf", {}, {std::bit_cast<uint32_t>(0x1p30f)}},
    {"cosf", {}, {std::bit_cast<uint32_t>(INFINITY)}},
  };
  const std::vector<uint8_t> Before(reinterpret_cast<uint8_t*>(G.Address(DATA)), reinterpret_cast<uint8_t*>(G.Address(DATA + PAGE)));
  uint64_t Site = TEXT;
  for (const auto& [Name, X, XMM0] : Cases) {
    CAPTURE(Name);
    G.PutCaller(Site, Name, How);
    CHECK(G.HasLeaf(Site));
    for (int i = 0; i < 2; ++i) {
      const auto R = G.Run(Site, X, {XMM0});
      CHECK(R.Ordinary == 1);
      CHECK(R.RAX == ORDINARY);
      CHECK(R.XMM0 == XMM0);
      CHECK(R.Kept);
      CHECK(G.Reg(FEXCore::X86State::REG_RCX) == X[0]);
      CHECK(G.Reg(FEXCore::X86State::REG_RDX) == X[1]);
      CHECK(G.Reg(FEXCore::X86State::REG_R8) == X[2]);
      CHECK(G.Reg(FEXCore::X86State::REG_R10) == 0x7000 + FEXCore::X86State::REG_R10);
      CHECK(G.Reg(FEXCore::X86State::REG_R11) == 0x7000 + FEXCore::X86State::REG_R11);
    }
    CHECK(memcmp(Before.data(), reinterpret_cast<void*>(G.Address(DATA)), PAGE) == 0);
    Site += 0x40;
  }
}

TEST_CASE("NativeLeafCalls - calls that refuse leave nothing behind on the call-return stack") {
  const auto Inlining = GENERATE(as<Options> {}, Options {}, Options {{CONFIG_INLINECALLS, "256"}}, Options {{CONFIG_INLINECALLS_SMALL, "16"}},
                                 Options {{CONFIG_INLINECALLS, "256"}, {CONFIG_INLINECALLS_SMALL, "16"}});
  const auto IndirectCallCache = GENERATE("0", "1");
  const auto OutOfLine = GENERATE("0", "1");
  const auto How = GENERATE(Via::Slot, Via::Stub);
  CAPTURE(Inlining.size(), IndirectCallCache, OutOfLine, static_cast<int>(How));
  auto Set = On;
  Set.insert(Set.end(), Inlining.begin(), Inlining.end());
  Set.emplace_back(CONFIG_INDIRECTCALLCACHE, IndirectCallCache);
  Set.emplace_back(CONFIG_RETURNLOOKUPOUTOFLINE, OutOfLine);
  Guest G {Set};
  G.Put(DATA + 0x100, CriticalSection {.LockCount = 0, .RecursionCount = 1, .OwningThread = THREAD_ID + 4});
  G.PutCaller(TEXT, "EnterCriticalSection", How);
  REQUIRE(G.HasLeaf(TEXT));
  // r9 calls of the caller, through r8 as an inlined caller has no leaf calls
  constexpr uint64_t Loop = TEXT + 0x100;
  G.PutCode(Loop, {0x48, 0x83, 0xEC, 0x28,        // sub rsp, 0x28
                   0x41, 0xFF, 0xD0,              // call r8
                   0x41, 0x83, 0xE9, 0x01,        // sub r9d, 1
                   0x75, 0xF7,                    // jnz to the call
                   0x48, 0x83, 0xC4, 0x28, 0xC3}); // add rsp, 0x28; ret

  const auto Depth = [&](uint64_t Calls) {
    const auto R = G.Run(Loop, {G.Address(DATA + 0x100), 0, G.Address(TEXT), Calls});
    CHECK(!R.Fault);
    CHECK(R.Ordinary == Calls);
    CHECK(R.Kept);
    return G.State().callret_sp;
  };
  const uint64_t Once = Depth(1);
  CHECK(Depth(2) == Once);
  CHECK(Depth(200) == Once);
}

TEST_CASE("NativeLeafCalls - every other call is the ordinary one") {
  const std::pair<const char*, std::function<void(Guest&)>> Changes[] = {
    {"nothing", {}},
    {"slot writable", [](Guest& G) { FakeNT::Memory.Protect[G.Address(SLOTS)] = PAGE_READWRITE; }},
    {"slot not in an image", [](Guest&) { FakeNT::Memory.Type = MEM_PRIVATE; }},
    {"slot not aligned",
     [](Guest& G) {
       G.Put(SLOTS + 0x801, G.Address(DLL_ENTRIES));
       G.Put<int32_t>(TEXT + Guest::CALL_AT + 2, static_cast<int32_t>(SLOTS + 0x801 - (TEXT + Guest::CALL_AT + 6)));
     }},
    {"entry hooked", [](Guest& G) { G.Put<uint8_t>(DLL_ENTRIES, 0x49); }},
    {"function changed", [](Guest& G) { G.Put<uint8_t>(DLL_FUNCTIONS + 20, 0xFF); }},
    {"the rest of the function changed", [](Guest& G) { G.Put<uint8_t>(DLL_REST + REST_SIZE - 1, 0xFF); }},
    {"the rest of the function writable", [](Guest& G) { G.WritablePage = DLL_FUNCTIONS + PAGE; }},
    {"function changed before its range is known",
     [](Guest& G) { G.ChangeInQuery = {DLL_FUNCTIONS, [&G] { G.Put<uint8_t>(DLL_FUNCTIONS + 20, 0xFF); }}; }},
    // By way of another jump to the same function
    {"entry changed before its range is known",
     [](Guest& G) {
       G.ChangeInQuery = {DLL_ENTRIES, [&G] {
                            constexpr uint64_t Jump = DLL_FUNCTIONS + PAGE;
                            G.Put<uint32_t>(Jump, 0x14000000U | ((-PAGE / 4) & 0x03FFFFFFU));
                            G.Put(DLL_ENTRIES + 10, static_cast<int32_t>(Jump - (DLL_ENTRIES + 14)));
                          }};
     }},
    {"entry writable", [](Guest& G) { G.WritablePage = DLL_ENTRIES; }},
    {"function writable", [](Guest& G) { G.WritablePage = DLL_FUNCTIONS; }},
    {"function validated", [](Guest& G) { G.ValidatedPage = DLL_FUNCTIONS; }},
    {"image gone", [](Guest& G) { G.Leaves->HandleImageUnmap(G.Address(DLL), IMAGE_SIZE - DLL); }},
    {"outside of the ABIFlags range", [](Guest& G) { G.Context().SetABIFlagsRange(0, 1); }},
    {"trap flag", [](Guest& G) { G.State().flags[FEXCore::X86State::RFLAG_TF_RAW_LOC] = 1; }},
    {"debug registers", [](Guest& G) { G.State().Dr7 = 1; }},
  };
  for (const auto& [Name, Change] : Changes) {
    CAPTURE(Name);
    Guest G {On};
    G.PutCaller(TEXT, "floorf", Via::Slot);
    if (Change) {
      Change(G);
    }
    CHECK(G.HasLeaf(TEXT) == !Change);
    CHECK(G.Watches(DLL_FUNCTIONS) == !Change);
  }

  const std::pair<const char*, std::function<void(Guest&)>> StubChanges[] = {
    {"nothing", {}},
    {"stub writable", [](Guest& G) { G.WritablePage = STUBS; }},
    {"stub validated", [](Guest& G) { G.ValidatedPage = STUBS; }},
    {"another stub", [](Guest& G) { G.Put<uint8_t>(STUBS + 1, 0x24); }},
    {"the DLL's slot writable", [](Guest& G) { FakeNT::Memory.Protect[G.Address(DLL_SLOTS)] = PAGE_READWRITE; }},
    // The caller's stub to the DLL's jump to the caller's stub and so on
    {"stubs in a circle", [](Guest& G) { G.Put(DLL_SLOTS, G.Address(STUBS)); }},
  };
  for (const auto& [Name, Change] : StubChanges) {
    CAPTURE(Name);
    Guest G {On};
    G.PutCaller(TEXT, "floorf", Via::Forward);
    if (Change) {
      Change(G);
    }
    CHECK(G.HasLeaf(TEXT) == !Change);
  }

  // One option missing, or one that rules it out
  for (size_t Left = 0; Left < On.size(); ++Left) {
    CAPTURE(Left);
    auto Set = On;
    Set.erase(Set.begin() + Left);
    Guest G {Set};
    G.PutCaller(TEXT, "floorf", Via::Slot);
    CHECK_FALSE(G.HasLeaf(TEXT));
    const auto R = G.Run(TEXT);
    CHECK(R.Ordinary == 1);
    CHECK(R.RAX == ORDINARY);
    CHECK(R.Kept);
  }
  {
    auto Set = On;
    Set.emplace_back(CONFIG_SMCCHECKS, "2");
    Guest G {Set};
    G.PutCaller(TEXT, "floorf", Via::Slot);
    CHECK_FALSE(G.HasLeaf(TEXT));
  }
  {
    Guest G {On, true};
    G.PutCaller(TEXT, "floorf", Via::Slot);
    CHECK_FALSE(G.HasLeaf(TEXT));
  }
  {
    Guest G {On, false, false};
    G.PutCaller(TEXT, "floorf", Via::Slot);
    CHECK_FALSE(G.HasLeaf(TEXT));
  }
  {
    Guest G {On};
    G.PutCaller(TEXT, "patched", Via::Slot);
    CHECK_FALSE(G.HasLeaf(TEXT));
    // call [rax + disp32], with the displacement of one through the slot
    G.PutCaller(TEXT + 0x40, "floorf", Via::Slot);
    G.Put<uint8_t>(TEXT + 0x40 + Guest::CALL_AT + 1, 0x90);
    CHECK_FALSE(G.HasLeaf(TEXT + 0x40));
    auto* const Impl = static_cast<FEXCore::Context::ContextImpl*>(&G.Context());
    G.PutCaller(TEXT + 0x80, "floorf", Via::Slot);
    REQUIRE(Impl->CompileSingleStep(G.ThreadState()->CurrentFrame, G.Address(TEXT + 0x80 + Guest::CALL_AT)) != 0);
    CHECK_FALSE(G.Watches(DLL_FUNCTIONS));
  }
}

TEST_CASE("NativeLeafCalls - a change of any page a call follows drops the caller") {
  const auto Page = GENERATE(SLOTS, STUBS, DLL_SLOTS, DLL_ENTRIES, DLL_FUNCTIONS, DLL_FUNCTIONS + PAGE);
  // FEX keeps a block it compiles again, to map it once more while the code is the same
  const bool DroppedBefore = GENERATE(false, true);
  CAPTURE(Page, DroppedBefore);
  Guest G {On};
  G.PutCaller(TEXT, "floorf", Via::Forward);
  REQUIRE(G.HasLeaf(TEXT));
  CHECK(G.Watches(Page));
  CHECK(G.Run(TEXT).Ordinary == 0);
  if (DroppedBefore) {
    G.InvalidatePage(TEXT);
    CHECK(G.Run(TEXT).Ordinary == 0);
  }

  if (!Guest::IsCode(Page)) {
    CHECK(G.Protect(Page, PAGE_READWRITE, TEXT));
    // Another function's entry
    G.Put(Page + (Page == SLOTS ? 0x400 : 0), G.Address(DLL_ENTRIES + 32));
  } else {
    G.WritablePage = Page;
    G.InvalidatePage(Page);
  }
  CHECK_FALSE(G.HasBlock(TEXT));
  CHECK_FALSE(G.HasLeaf(TEXT));
  const auto R = G.Run(TEXT);
  CHECK(R.Ordinary == 1);
  CHECK(R.Kept);
}

TEST_CASE("NativeLeafCalls - a fault in a leaf is the call's") {
  const auto How = GENERATE(Via::Slot, Via::Stub);
  Guest G {On};
  REQUIRE(mprotect(reinterpret_cast<void*>(G.Address(MISSING)), PAGE, PROT_NONE) == 0);
  G.PutCaller(TEXT, "memcpy", How);
  // A call before it in the same block, so that the block's start isn't the answer
  G.PutCaller(TEXT + 0x40, "memmove", How);
  G.PutCode(TEXT + Guest::CallEnd(How) + 4, {0xEB, static_cast<uint8_t>(0x40 - Guest::CallEnd(How) - 6)}); // jmp TEXT + 0x40
  const auto R = G.Run(TEXT, {G.Address(MISSING - 100), G.Address(DATA), 100});
  CHECK(!R.Fault);

  const auto Faulted = G.Run(TEXT, {G.Address(MISSING - 100), G.Address(DATA), 300});
  REQUIRE(Faulted.Fault);
  CHECK(*Faulted.Fault >= G.Address(MISSING));
  CHECK(*Faulted.Fault < G.Address(MISSING + PAGE));
  const uint64_t Site = NativeLeaves::CallSite(G.LastLR);
  CHECK(G.Context().IsAddressInCodeBuffer(G.ThreadState(), Site));
  CHECK(G.Context().RestoreRIPFromHostPC(G.ThreadState(), Site) == G.Address(TEXT + Guest::CALL_AT));
}

TEST_CASE("NativeLeafCalls - a fault in the ordinary call after a refusal is the call's") {
  const auto How = GENERATE(Via::Slot, Via::Stub);
  Guest G {On};
  G.PutCaller(TEXT, "sqrtf", How);
  REQUIRE(G.HasLeaf(TEXT));
  CHECK(G.Run(TEXT, {}, {V128 {std::bit_cast<uint32_t>(-1.0f)}}).Ordinary == 1);

  // The branch after the call goes to the block that pushes the return address
  const auto* const Branch = reinterpret_cast<const vixl::aarch64::Instruction*>(G.LastLR);
  REQUIRE(Branch->IsCondBranchImm());
  const auto Refused = reinterpret_cast<uint64_t>(Branch->GetImmPCOffsetTarget());
  for (uint64_t PC = Refused; PC < Refused + 16; PC += 4) {
    CHECK(G.Context().RestoreRIPFromHostPC(G.ThreadState(), PC) == G.Address(TEXT + Guest::CALL_AT));
  }
}

TEST_CASE("NativeLeafCalls - a suspend's copy of the call comes back to the copy, and a fault there is the call's") {
  using namespace FEX::Windows::SuspendRelocator;
  Guest G {On};
  G.PutCaller(TEXT, "sqrtf", Via::Slot);
  REQUIRE(G.HasLeaf(TEXT));
  CHECK(G.Run(TEXT).Ordinary == 0);
  const uint64_t Call = NativeLeaves::CallSite(G.LastLR);
  const uint32_t Word = *reinterpret_cast<const uint32_t*>(Call);
  REQUIRE(FEX::Windows::SuspendRelocator::detail::IsBLR(Word));

  alignas(64) static uint8_t Scratch[kScratchBufferSize];
  const uint64_t Begin = Call - 4;
  const uint64_t SafePoints[] = {Begin, Call + 8};
  RelocateResult Copy;
  REQUIRE(RelocateWindow(Begin, Begin, Call + 8, SafePoints, Scratch, sizeof(Scratch), Mode::Suspend, 0x100, Copy));
  const auto Trap = std::ranges::find(Copy.Traps, TrapKind::IndirectCall, &TrapEntry::Kind);
  REQUIRE(Trap != Copy.Traps.end());
  CHECK(Trap->OrigPC == Call);
  // HandleSuspendXOLTrap makes this the leaf's lr
  CHECK(Copy.LookupOrigPC(NativeLeaves::CallSite(Trap->ScratchNextPC)) == Call);
}

TEST_CASE("NativeLeafCalls - a suspend that waited for a leaf goes on through its refusal to the function") {
  using namespace FEX::Windows::SuspendRelocator;
  const auto How = GENERATE(Via::Slot, Via::Stub);
  Guest G {On};
  G.Context().SetSuspendWithoutPollActive(true);
  G.PutCaller(TEXT, "sqrtf", How);
  REQUIRE(G.HasLeaf(TEXT));
  CHECK(G.Run(TEXT, {}, {V128 {std::bit_cast<uint32_t>(-1.0f)}}).Ordinary == 1);

  // The leaf must not run again, so the code after it is no safe point: Module.cpp copies it to run out of line, up to
  // where it leaves the unit
  FEXCore::Context::Context::SuspendBlockInfo Info;
  REQUIRE(G.Context().LookupSuspendBlockInfo(G.ThreadState(), G.LastLR, Info));
  CHECK(!Info.IsAtSafePoint);
  uint64_t Begin {}, End {};
  REQUIRE(ComputeWindow(G.LastLR, Info.CodeBegin, Info.SubblocksEnd, Info.SafePoints, Begin, End));
  alignas(64) static uint8_t Scratch[kScratchBufferSize];
  RelocateResult Copy;
  REQUIRE(RelocateWindow(G.LastLR, Begin, End, Info.SafePoints, Scratch, sizeof(Scratch), Mode::Suspend, 0x100, Copy));

  const auto RefusedAt = [](uint64_t PC) {
    const auto* const Branch = reinterpret_cast<const vixl::aarch64::Instruction*>(PC);
    REQUIRE(Branch->IsCondBranchImm());
    return reinterpret_cast<uint64_t>(Branch->GetImmPCOffsetTarget());
  };
  const uint64_t Refused = RefusedAt(G.LastLR);
  CHECK(!FEX::Windows::SuspendRelocator::detail::ContainsSorted(Info.SafePoints, Refused));
  CHECK(Copy.LookupOrigPC(RefusedAt(Copy.ScratchEntryPC)) == Refused);
  // The call leaves as a jump, as its return is unknown
  const auto Kind = How == Via::Slot ? TrapKind::IndirectBranch : TrapKind::DirectBranch;
  const auto Exit = std::ranges::find_if(Copy.Traps, [&](const auto& Trap) { return Trap.OrigPC >= Refused && Trap.Kind == Kind; });
  REQUIRE(Exit != Copy.Traps.end());
  if (How == Via::Stub) {
    REQUIRE(G.Context().LookupSuspendBlockInfo(G.ThreadState(), Exit->TargetHostPC, Info));
    CHECK(Info.IsAtSafePoint);
    CHECK(Info.SafePointRIP == G.Address(STUBS + 32 * Guest::Index("sqrtf")));
  }
}

TEST_CASE("NativeLeaves - the exports of an image that isn't what it seems") {
  Guest G {On};
  const auto Count = [&](const std::function<void()>& Change) {
    std::vector<uint8_t> Saved(reinterpret_cast<uint8_t*>(G.Address(DLL)), reinterpret_cast<uint8_t*>(G.Address(DLL_ENTRIES)));
    Change();
    G.Leaves->HandleImageUnmap(G.Address(DLL), IMAGE_SIZE - DLL);
    G.Leaves->HandleImageMap("leaf.dll", G.Address(DLL));
    memcpy(reinterpret_cast<void*>(G.Address(DLL)), Saved.data(), Saved.size());
    size_t Found = 0;
    fextl::set<uint64_t> Pages;
    for (size_t i = 0; i < Guest::Names.size(); ++i) {
      Found += G.Leaves->Find(G, G.ThreadState(), G.Address(DLL_ENTRIES + 32 * i), Pages).has_value();
    }
    return Found;
  };
  CHECK(Count([] {}) == Guest::Names.size() - 1);
  CHECK(Count([&] { G.Put<uint16_t>(DLL, 0); }) == 0);
  CHECK(Count([&] { G.Put<uint32_t>(DLL_NT, 0); }) == 0);
  CHECK(Count([&] { G.Put<uint16_t>(DLL_NT + 0x18, 0x10B); }) == 0);
  CHECK(Count([&] { G.Put<uint32_t>(DLL_NT + 0x88, 0); }) == 0);
  CHECK(Count([&] { G.Put<uint32_t>(DLL_EXPORTS + 0x18, 0); }) == 0);
  // One that is forwarded has the address of a string in the export directory
  CHECK(Count([&] { G.Put<uint32_t>(DLL_EXPORTS + 0x100, DLL_EXPORTS + 0x380 - DLL); }) == Guest::Names.size() - 2);
  CHECK(Count([&] { G.Put<uint32_t>(DLL_EXPORTS + 0x100, 0x7FFFFFFF); }) == Guest::Names.size() - 2);

  // The engine's own table knows none of this
  NativeLeaves Engine;
  fextl::set<uint64_t> Pages;
  Engine.HandleImageMap("ucrtbase.dll", G.Address(DLL));
  CHECK_FALSE(Engine.Find(G, G.ThreadState(), G.Address(DLL_ENTRIES), Pages).has_value());
}
