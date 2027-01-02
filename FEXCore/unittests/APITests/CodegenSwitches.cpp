// SPDX-License-Identifier: MIT
// jdrly/gw2-on-mac#739: guest code with FEX_RDTSCP, FEX_CODEGENCUTS, FEX_IFCONVERSION and FEX_INLINECALLS_CLONELEAF. What
// it leaves has to be the same with and without the switch, and the host code shows that the switch did its work.
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "../../../Source/Common/HostFeatures.h"
#include "HostCode.h"
#include "TestContext.h"

#include "Interface/Context/Context.h"
#include "Interface/Core/Frontend.h"

#include <FEXCore/Config/Config.h>
#include <FEXCore/Core/HostFeatures.h>
#include <FEXCore/Debug/InternalThreadState.h>
#include <FEXCore/Utils/TypeDefines.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <functional>
#include <initializer_list>
#include <random>
#include <string>
#include <string_view>
#include <sys/mman.h>
#include <utility>
#include <vector>

namespace {
using namespace FEXCore;
using namespace FEXCore::Config;
constexpr uint64_t PAGE = Utils::FEX_PAGE_SIZE;

using Bytes = std::vector<uint8_t>;
using Options = std::vector<std::pair<ConfigOption, const char*>>;

constexpr uint32_t CF = 1U << X86State::RFLAG_CF_RAW_LOC;
constexpr uint32_t PF = 1U << X86State::RFLAG_PF_RAW_LOC;
constexpr uint32_t ZF = 1U << X86State::RFLAG_ZF_RAW_LOC;
constexpr uint32_t SF = 1U << X86State::RFLAG_SF_RAW_LOC;
constexpr uint32_t OF = 1U << X86State::RFLAG_OF_RAW_LOC;
// Not AF, which a logical instruction leaves undefined
constexpr uint32_t FLAGS = CF | PF | ZF | SF | OF;

// What guest code gets, and what it leaves
struct Machine {
  std::array<uint64_t, 16> GPRs {};
  std::array<std::array<uint64_t, 2>, 16> XMMs {};
  uint32_t Flags {};
  std::array<uint32_t, 16> Data {}; // rdi points to it
  std::array<uint64_t, 2> Pushed {};
  bool operator==(const Machine&) const = default;
};

// At the same addresses for every guest, so that what two of them leave can be compared
alignas(PAGE) std::array<uint8_t, 64 * PAGE> Text;
alignas(16) std::array<uint64_t, 512> Stack;
alignas(16) std::array<uint32_t, 16> Data;

FEXCore::HostFeatures BaseFeatures() {
  FEXCore::HostFeatures Features {};
  Features.DCacheLineLog2 = 6;
  Features.SupportsAtomics = true;
  Features.ProcessFeatures.HostType = FEXCore::HostFeatures::HostTypeEnum::Arm64ec;
  Features.ProcessFeatures.Is64BitMode = true;
  return Features;
}

// One at a time, as the BlockRecords are the process's
class Guest final {
public:
  explicit Guest(const Options& Set, FEXCore::HostFeatures Features = BaseFeatures()) {
    Initialize();
    const auto Host = FEX::FetchHostFeatures(true);
    Features.SupportsFlagM = Host.SupportsFlagM;
    Features.SupportsFlagM2 = Host.SupportsFlagM2;
    FEXCore::Config::Set(CONFIG_IS64BIT_MODE, "1");
    FEXCore::Config::Set(CONFIG_MULTIBLOCK, "1");
    FEXCore::Config::Set(CONFIG_MAXINST, "500");
    EnableSimulatorRuntimeCalls();
    for (const auto& [Option, Value] : Set) {
      FEXCore::Config::Set(Option, Value);
    }

    CTX = Context::Context::CreateNewContext(Features);
    CTX->SetSyscallHandler(&Syscall);
    CTX->SetSignalDelegator(&Signal);
    REQUIRE(CTX->InitCore());
    Thread = CTX->CreateThread(nullptr);
    REQUIRE(Thread != nullptr);
    Init64BitGDT(Thread->CurrentFrame->State, Gdt);
    constexpr auto CallRetSize = Core::InternalThreadState::CALLRET_STACK_SIZE;
    Thread->CallRetStackBase = mmap(nullptr, CallRetSize, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    REQUIRE(Thread->CallRetStackBase != MAP_FAILED);
    Thread->CurrentFrame->Pointers.ThunkCallbackRet = Add({0x0F, 0x3E}); // FEX's CALLBACKRET
  }

  ~Guest() {
    void* const CallRetStack = Thread->CallRetStackBase;
    CTX->DestroyThread(Thread);
    CTX.reset();
    Shutdown();
    munmap(CallRetStack, Core::InternalThreadState::CALLRET_STACK_SIZE);
  }

  // Gives the address of the code
  uint64_t Add(const Bytes& Code) {
    const uint64_t Begin = End;
    End += (Code.size() + 63) & ~63ULL;
    REQUIRE(End <= Text.size());
    std::ranges::copy(Code, Text.begin() + Begin);
    return reinterpret_cast<uint64_t>(Text.data()) + Begin;
  }

  Machine Run(uint64_t Function, Machine M) {
    auto& State = Thread->CurrentFrame->State;
    Data = M.Data;
    Stack.fill(0);
    M.GPRs[X86State::REG_RDI] = reinterpret_cast<uint64_t>(Data.data());
    M.GPRs[X86State::REG_RSP] = reinterpret_cast<uint64_t>(&Stack[256]);
    std::ranges::copy(M.GPRs, State.gregs);
    memcpy(State.xmm.sse.data, M.XMMs.data(), sizeof(M.XMMs));
    CTX->SetFlagsFromCompactedEFLAGS(Thread, M.Flags);
    State.callret_sp = reinterpret_cast<uint64_t>(Thread->CallRetStackBase) + Core::InternalThreadState::CALLRET_STACK_SIZE / 4;
    CTX->HandleCallback(Thread, Function);

    std::ranges::copy(State.gregs, M.GPRs.begin());
    memcpy(M.XMMs.data(), State.xmm.sse.data, sizeof(M.XMMs));
    M.Flags = CTX->ReconstructCompactedEFLAGS(Thread, false, nullptr, 0) & FLAGS;
    M.Data = Data;
    M.Pushed = {Stack[255], Stack[254]};
    return M;
  }

  std::vector<std::string> HostCode(uint64_t Function) {
    const auto HostEntry = static_cast<Context::ContextImpl*>(CTX.get())->CompileBlock(Thread->CurrentFrame, Function, 0);
    REQUIRE(HostEntry != 0);
    return DisassembleBlock(CTX.get(), Thread, Records, HostEntry);
  }

  // The blocks of the last unit that are copies of cloned callees
  size_t ClonedBlocks() const {
    const auto& Blocks = Thread->FrontendDecoder->GetDecodedBlockInfo()->Blocks;
    return std::ranges::count_if(Blocks, [](const auto& Block) { return Block.CloneSite != 0; });
  }

private:
  // Before the first code buffer, and until the last is gone
  BlockRecords Records;
  DummySyscallHandler Syscall;
  DummySignalDelegator Signal;
  Core::CPUState::gdt_segment Gdt[32] {};
  fextl::unique_ptr<Context::Context> CTX;
  Core::InternalThreadState* Thread {};
  uint64_t End {};
};

size_t Count(const std::vector<std::string>& Lines, std::string_view Needle) {
  return std::ranges::count_if(Lines, [&](const auto& Line) { return Line.find(Needle) != std::string::npos; });
}

Bytes Join(std::initializer_list<Bytes> Parts) {
  Bytes Result;
  for (const auto& Part : Parts) {
    Result.insert(Result.end(), Part.begin(), Part.end());
  }
  return Result;
}

Machine RandomMachine(std::mt19937_64& Random) {
  // Both zeroes, a quiet and a signaling NaN, an infinity, a denormal and two numbers
  static constexpr std::array<uint32_t, 8> Floats {0x00000000, 0x80000000, 0x7FC12345, 0xFFA00001,
                                                   0x7F800000, 0x00000001, 0x3FC00000, 0xC0200000};
  const auto Float = [&] {
    return Floats[Random() % Floats.size()];
  };
  Machine M;
  std::ranges::generate(M.GPRs, std::ref(Random));
  M.GPRs[X86State::REG_RSI] %= 8;
  for (auto& XMM : M.XMMs) {
    std::ranges::generate(XMM, [&] { return static_cast<uint64_t>(Float()) << 32 | Float(); });
  }
  std::ranges::generate(M.Data, Float);
  M.Flags = Random() & FLAGS;
  return M;
}

struct Program {
  const char* Name;
  Bytes Code;
};

struct Outcome {
  std::vector<std::string> Host;
  size_t ClonedBlocks;
  std::vector<Machine> Left;
};

// Runs every program on the same random machines
std::vector<Outcome> RunAll(const std::vector<Program>& Programs, const Options& Set) {
  Guest G {Set};
  std::vector<Outcome> Result;
  for (const auto& Program : Programs) {
    const uint64_t Function = G.Add(Program.Code);
    auto& Out = Result.emplace_back(Outcome {.Host = G.HostCode(Function), .ClonedBlocks = G.ClonedBlocks()});
    std::mt19937_64 Random {739};
    for (int i = 0; i < 200; ++i) {
      Out.Left.push_back(G.Run(Function, RandomMachine(Random)));
    }
  }
  return Result;
}
} // namespace

TEST_CASE("CodegenSwitches - rdtscp reads the counter without a barrier, and the CPU index from TPIDR_EL0") {
  const bool ECV = GENERATE(false, true);
  const bool HasIndex = GENERATE(false, true);
  CAPTURE(ECV, HasIndex);
  auto Features = BaseFeatures();
  Features.SupportsECV = ECV;
  Features.SupportsCPUIndexInTPIDR = HasIndex;
  Guest G {{}, Features};
  const auto Host = G.HostCode(G.Add({0x0F, 0x01, 0xF9, 0xC3})); // rdtscp; ret

  CHECK(Count(Host, "S3_3_c14_c0_6") == (HasIndex && ECV));  // CNTVCTSS_EL0
  CHECK(Count(Host, "S3_3_c14_c0_2") == (HasIndex && !ECV)); // CNTVCT_EL0
  CHECK(Count(Host, "isb") == (HasIndex && !ECV));
  CHECK(Count(Host, "dmb") == 0);
  CHECK(Count(Host, "S3_3_c13_c0_2") == HasIndex); // TPIDR_EL0
  CHECK(Count(Host, "#0xfff") == HasIndex);
  CHECK(Count(Host, "S3_3_c13_c0_3") == 0); // TPIDRRO_EL0
}

TEST_CASE("CodegenSwitches - FEAT_ECV is enough for the counter with FEX_RDTSCP") {
  const auto SupportsECV = [](const char* RDTSCP, const char* Registers) {
    Initialize();
    Set(CONFIG_RDTSCP, RDTSCP);
    Set(CONFIG_CPUFEATUREREGISTERS, Registers);
    const bool Result = FEX::FetchHostFeatures(true).SupportsECV;
    Shutdown();
    return Result;
  };
  CHECK_FALSE(SupportsECV("1", "mmfr0=0"));
  CHECK(SupportsECV("1", "mmfr0=1000000000000000"));
  CHECK(SupportsECV("1", "mmfr0=2000000000000000"));
  CHECK_FALSE(SupportsECV("0", "mmfr0=1000000000000000"));
  CHECK(SupportsECV("0", "mmfr0=2000000000000000"));
}

TEST_CASE("CodegenSwitches - FEX_CODEGENCUTS shortens the code") {
  constexpr uint8_t JS = 0x78, JNS = 0x79;
  // mov eax, 1; add eax, edx; ret, or the same with 2. Both ways write every flag, so that the jump is their last reader.
  const auto Jump = [](uint8_t Jcc) -> Bytes {
    return {Jcc, 0x08, 0xB8, 1, 0, 0, 0, 0x01, 0xD0, 0xC3, 0xB8, 2, 0, 0, 0, 0x01, 0xD0, 0xC3};
  };
  const std::vector<Program> Programs {
    {"lea eax, [rcx + 1]", {0x8D, 0x41, 0x01, 0xC3}},
    {"lea eax, [rcx + rdx*4 - 8]", {0x8D, 0x44, 0x91, 0xF8, 0xC3}},
    {"test ecx, ecx; js", Join({{0x85, 0xC9}, Jump(JS)})},
    {"test rcx, rcx; jns", Join({{0x48, 0x85, 0xC9}, Jump(JNS)})},
    {"test cl, cl; js", Join({{0x84, 0xC9}, Jump(JS)})},
    {"test cx, cx; js", Join({{0x66, 0x85, 0xC9}, Jump(JS)})},
    {"test ecx, 0x80000001; jns", Join({{0xF7, 0xC1, 0x01, 0x00, 0x00, 0x80}, Jump(JNS)})},
    {"cmp rcx, 0; js", Join({{0x48, 0x83, 0xF9, 0x00}, Jump(JS)})},
    {"sahf; js", Join({{0x9E}, Jump(JS)})},
    {"movaps xmm1, xmm0; mulps xmm1, xmm0", {0x0F, 0x28, 0xC8, 0x0F, 0x59, 0xC8, 0xC3}},
    {"movd xmm0, ecx; cvtdq2pd xmm0, xmm0; addsd xmm0, xmm1",
     {0x66, 0x0F, 0x6E, 0xC1, 0xF3, 0x0F, 0xE6, 0xC0, 0xF2, 0x0F, 0x58, 0xC1, 0xC3}},
    {"movss xmm0, [rdi]; movaps xmm1, xmm2; andnps xmm1, xmm0; addss xmm1, xmm3",
     {0xF3, 0x0F, 0x10, 0x07, 0x0F, 0x28, 0xCA, 0x0F, 0x55, 0xC8, 0xF3, 0x0F, 0x58, 0xCB, 0xC3}},
    {"movss xmm0, [rdi]; movss xmm1, [rdi + 4]; unpcklps xmm0, xmm1; addsd xmm0, xmm2",
     {0xF3, 0x0F, 0x10, 0x07, 0xF3, 0x0F, 0x10, 0x4F, 0x04, 0x0F, 0x14, 0xC1, 0xF2, 0x0F, 0x58, 0xC2, 0xC3}},
    {"movss xmm0, [rdi]; insertps xmm0, xmm1, 0x10; addsd xmm0, xmm2",
     {0xF3, 0x0F, 0x10, 0x07, 0x66, 0x0F, 0x3A, 0x21, 0xC1, 0x10, 0xF2, 0x0F, 0x58, 0xC2, 0xC3}},
    {"movss xmm0, [rdi]; movss [rdi + 8], xmm0; movaps xmm1, xmm0; addss xmm3, xmm1; addss xmm1, xmm2",
     {0xF3, 0x0F, 0x10, 0x07, 0xF3, 0x0F, 0x11, 0x47, 0x08, 0x0F, 0x28, 0xC8, 0xF3, 0x0F, 0x58, 0xD9, 0xF3, 0x0F, 0x58, 0xCA, 0xC3}},
  };

  const Options Extended {{CONFIG_SCALARUPPER, "1"}, {CONFIG_COPYPROP, "1"}, {CONFIG_BITTESTFOLD, "1"}};
  auto WithCuts = Extended;
  WithCuts.emplace_back(CONFIG_CODEGENCUTS, "1");
  const auto Off = RunAll(Programs, Extended);
  const auto On = RunAll(Programs, WithCuts);
  for (size_t i = 0; i < Programs.size(); ++i) {
    CAPTURE(Programs[i].Name);
    CHECK(On[i].Host.size() < Off[i].Host.size());
    CHECK(On[i].Left == Off[i].Left);
  }
}

TEST_CASE("CodegenSwitches - shuffles of a single register with FEX_CODEGENCUTS") {
  Guest G {{{CONFIG_CODEGENCUTS, "1"}}};
  Machine M;
  M.XMMs[0] = {0x1111'1111'0000'0000, 0x3333'3333'2222'2222};
  for (uint32_t Order = 0; Order < 256; ++Order) {
    CAPTURE(Order);
    std::array<uint64_t, 2> Expected {};
    for (uint32_t i = 0; i < 4; ++i) {
      const uint64_t Lane = (Order >> (2 * i) & 3) * 0x1111'1111ULL;
      Expected[i / 2] |= Lane << (i % 2 * 32);
    }
    const auto Selector = static_cast<uint8_t>(Order);
    CHECK(G.Run(G.Add({0x66, 0x0F, 0x70, 0xC8, Selector, 0xC3}), M).XMMs[1] == Expected); // pshufd xmm1, xmm0, Order
    CHECK(G.Run(G.Add({0x0F, 0xC6, 0xC0, Selector, 0xC3}), M).XMMs[0] == Expected);       // shufps xmm0, xmm0, Order
  }

  for (const uint8_t High : {0, 1}) {
    CAPTURE(High);
    const auto Function = G.Add({0x66, 0x0F, static_cast<uint8_t>(0x6C + High), 0xC0, 0xC3}); // punpcklqdq or punpckhqdq xmm0, xmm0
    CHECK(Count(G.HostCode(Function), "dup ") == 1);
    CHECK(G.Run(Function, M).XMMs[0] == std::array {M.XMMs[0][High], M.XMMs[0][High]});
  }
}

TEST_CASE("CodegenSwitches - rep movsb with FEX_CODEGENCUTS copies as byte by byte") {
  const auto Tail = GENERATE("0", "1");
  CAPTURE(Tail);
  Guest G {{{CONFIG_CODEGENCUTS, "1"}, {CONFIG_MEMCPYTAIL, Tail}}};
  const auto Function = G.Add({0x4C, 0x89, 0xC7, 0xF3, 0xA4, 0xC3}); // mov rdi, r8; rep movsb; ret
  const auto Copy = [&](uint8_t* Destination, const uint8_t* Source, uint64_t Length) {
    Machine M;
    M.GPRs[X86State::REG_RCX] = Length;
    M.GPRs[X86State::REG_RSI] = reinterpret_cast<uint64_t>(Source);
    M.GPRs[X86State::REG_R8] = reinterpret_cast<uint64_t>(Destination);
    return G.Run(Function, M);
  };

  constexpr int Source = 128;
  std::array<uint8_t, 512> Buffer;
  for (int Distance = -64; Distance <= 64; ++Distance) {
    for (const uint64_t Length : {0, 1, 15, 16, 31, 32, 33, 63, 64, 65, 96, 130}) {
      CAPTURE(Distance, Length);
      for (size_t i = 0; i < Buffer.size(); ++i) {
        Buffer[i] = static_cast<uint8_t>(i * 7);
      }
      auto Expected = Buffer;
      for (uint64_t i = 0; i < Length; ++i) {
        Expected[Source + Distance + i] = Expected[Source + i];
      }
      const auto Left = Copy(&Buffer[Source + Distance], &Buffer[Source], Length);
      REQUIRE(Buffer == Expected);
      REQUIRE(Left.GPRs[X86State::REG_RCX] == 0);
      REQUIRE(Left.GPRs[X86State::REG_RSI] == reinterpret_cast<uint64_t>(&Buffer[Source]) + Length);
      REQUIRE(Left.GPRs[X86State::REG_RDI] == reinterpret_cast<uint64_t>(&Buffer[Source + Distance]) + Length);
    }
  }

  // A copy onto itself changes nothing, but it is a write
  void* const Memory = mmap(nullptr, PAGE, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  REQUIRE(Memory != MAP_FAILED);
  auto* const ReadOnly = static_cast<uint8_t*>(Memory) + Source;
  CHECK(CatchFault([&] { Copy(ReadOnly, ReadOnly, 96); }) == reinterpret_cast<uint64_t>(ReadOnly));
  munmap(Memory, PAGE);
}

TEST_CASE("CodegenSwitches - a branch around moves of two floats becomes fcsel and keeps their bits") {
  const bool Double = GENERATE(false, true);
  // A load zeroes the rest of the register. Without it the rest is unknown, and has to be moved too.
  const bool Load = GENERATE(true, false);
  const bool FlagsLive = GENERATE(true, false);
  CAPTURE(Double, Load, FlagsLive);
  Guest G {{{CONFIG_IFCONVERSION, "1"}}};

  // Both zeroes, a signaling NaN and a number
  const auto Values = Double ? std::array<uint64_t, 4> {0, 1ULL << 63, 0xFFF4'0000'0000'1234, 0x3FF8'0000'0000'0000} :
                               std::array<uint64_t, 4> {0, 1ULL << 31, 0xFFA0'1234, 0x3FC0'0000};
  const auto Number = [&](uint64_t Value) -> double {
    return Double ? std::bit_cast<double>(Value) : std::bit_cast<float>(static_cast<uint32_t>(Value));
  };

  constexpr uint8_t JP = 0x7A, JNP = 0x7B;
  for (const uint8_t Compare : {0x2E, 0x2F}) { // ucomis, comis
    for (const uint8_t Jcc : {0x72, 0x73, 0x74, 0x75, 0x76, 0x77, 0x7A, 0x7B}) {
      for (const bool Swap : {false, true}) {
        CAPTURE(Compare, Jcc, Swap);
        const uint8_t Scalar = Double ? 0xF2 : 0xF3;
        // jcc 1f; movaps xmm0, xmm1; 1:
        const Bytes Move {Jcc, 0x03, 0x0F, 0x28, 0xC1};
        // jcc 1f; movaps xmm2, xmm0; movaps xmm0, xmm1; movaps xmm1, xmm2; jmp 2f; 1: movaps xmm2, xmm0; 2:
        const Bytes Exchange {Jcc, 0x0B, 0x0F, 0x28, 0xD0, 0x0F, 0x28, 0xC1, 0x0F, 0x28, 0xCA, 0xEB, 0x03, 0x0F, 0x28, 0xD0};
        const auto Function = G.Add(Join({
          Load ? Bytes {Scalar, 0x0F, 0x10, 0x07, Scalar, 0x0F, 0x10, 0x4F, 0x08} : Bytes {}, // movs xmm0, [rdi]; movs xmm1, [rdi + 8]
          Double ? Bytes {0x66, 0x0F, Compare, 0xC1} : Bytes {0x0F, Compare, 0xC1},           // xmm0, xmm1
          Swap ? Exchange : Move,
          FlagsLive ? Bytes {0xC3} : Bytes {0x31, 0xC0, 0xC3}, // xor eax, eax; ret
        }));

        // PF isn't in NZCV, so a select by it has to overwrite the other flags
        const size_t Selects = Load && !(FlagsLive && (Jcc == JP || Jcc == JNP)) ? 1 + Swap : 0;
        const auto Host = G.HostCode(Function);
        CHECK(Count(Host, "fcsel") == Selects);
        CHECK(Count(Host, Double ? "fcsel d" : "fcsel s") == Selects);

        for (const uint64_t A : Values) {
          for (const uint64_t B : Values) {
            CAPTURE(A, B);
            Machine M;
            M.Data = std::bit_cast<std::array<uint32_t, 16>>(std::array<uint64_t, 8> {A, B});
            const uint64_t Above = Double ? 0 : 0x7777'7777'0000'0000;
            M.XMMs[0] = {A | Above, 0x5555'5555'5555'5555};
            M.XMMs[1] = {B | Above, 0x6666'6666'6666'6666};
            auto Expected = M.XMMs;
            if (Load) {
              Expected[0] = {A, 0};
              Expected[1] = {B, 0};
            }

            const bool Unordered = std::isnan(Number(A)) || std::isnan(Number(B));
            const bool Equal = Unordered || Number(A) == Number(B);
            const bool Less = Unordered || Number(A) < Number(B);
            // jb, je, jbe, js, jp. The odd opcodes are the opposites.
            const std::array Conditions {Less, Equal, Less || Equal, false, Unordered};
            const bool Taken = Conditions[(Jcc - 0x72) / 2] != (Jcc & 1);
            if (Swap) {
              Expected[2] = Expected[0];
            }
            if (!Taken) {
              std::swap(Expected[0], Expected[1]);
              Expected[1] = Swap ? Expected[1] : Expected[0];
            }

            const auto Left = G.Run(Function, M);
            CHECK(Left.XMMs == Expected);
            CHECK(Left.Flags == (FlagsLive ? (Less ? CF : 0) | (Equal ? ZF : 0) | (Unordered ? PF : 0) : ZF | PF));
          }
        }
      }
    }
  }
}

TEST_CASE("CodegenSwitches - what FEX_IFCONVERSION selects, and where it keeps the branch") {
  const Bytes Load2 {0xF3, 0x0F, 0x10, 0x07, 0xF3, 0x0F, 0x10, 0x4F, 0x04};                       // movss xmm0, [rdi]; movss xmm1, [rdi + 4]
  const auto Load4 = Join({Load2, {0xF3, 0x0F, 0x10, 0x57, 0x08, 0xF3, 0x0F, 0x10, 0x5F, 0x0C}}); // and xmm2, [rdi + 8]; xmm3, [rdi + 12]
  const Bytes Clamp1 {0x0F, 0x2F, 0xC1, 0x77, 0x03, 0x0F, 0x28, 0xC1};                            // comiss xmm0, xmm1; ja 1f; movaps xmm0, xmm1; 1:
  const Bytes Clamp2 {0x0F, 0x2F, 0xC2, 0x72, 0x03, 0x0F, 0x28, 0xC2};                            // comiss xmm0, xmm2; jb 1f; movaps xmm0, xmm2; 1:
  const Bytes Clamp3 {0x0F, 0x2F, 0xC3, 0x77, 0x03, 0x0F, 0x28, 0xC3};                            // comiss xmm0, xmm3; ja 1f; movaps xmm0, xmm3; 1:
  const Bytes Ret {0xC3};
  const Bytes KillFlagsRet {0x31, 0xC0, 0xC3}; // xor eax, eax; ret

  const std::vector<std::pair<Program, size_t>> Cases {
    // test esi, esi; je 1f; movaps xmm0, xmm1; 1:
    {{"a register", Join({Load2, {0x85, 0xF6, 0x74, 0x03, 0x0F, 0x28, 0xC1}, KillFlagsRet})}, 1},
    {{"a register, and a reader of the flags", Join({Load2, {0x85, 0xF6, 0x74, 0x03, 0x0F, 0x28, 0xC1}, Ret})}, 1},
    // test esi, 4; jne 1f; movaps xmm0, xmm1; 1:
    {{"a bit", Join({Load2, {0xF7, 0xC6, 4, 0, 0, 0, 0x75, 0x03, 0x0F, 0x28, 0xC1}, KillFlagsRet})}, 1},
    // comiss xmm0, xmm1; ja 1f; xorps xmm0, xmm0; 1:
    {{"zero", Join({Load2, {0x0F, 0x2F, 0xC1, 0x77, 0x03, 0x0F, 0x57, 0xC0}, Ret})}, 1},
    // movss xmm0, [rdi]; movsd xmm1, [rdi + 8]
    {{"a float and a double", Join({{0xF3, 0x0F, 0x10, 0x07, 0xF2, 0x0F, 0x10, 0x4F, 0x08}, Clamp1, Ret})}, 1},
    // comiss xmm0, xmm1; ja 1f; movss xmm0, [rdi + 8]; 1:
    {{"a load", Join({Load2, {0x0F, 0x2F, 0xC1, 0x77, 0x05, 0xF3, 0x0F, 0x10, 0x47, 0x08}, Ret})}, 0},
    // comiss xmm0, xmm1; ja 1f; movaps xmm0, xmm3; movaps xmm1, xmm3; movaps xmm2, xmm3; 1:
    {{"three registers", Join({Load4, {0x0F, 0x2F, 0xC1, 0x77, 0x09, 0x0F, 0x28, 0xC3, 0x0F, 0x28, 0xCB, 0x0F, 0x28, 0xD3}, Ret})}, 0},
    {{"two in a row", Join({Load4, Clamp1, Clamp2, Ret})}, 2},
    {{"three in a row", Join({Load4, Clamp1, Clamp2, Clamp3, Ret})}, 2},
    // test esi, esi; jne 1f; addss xmm0, [rdi]; 1:
    {{"a branch before the third", Join({Load4, Clamp1, Clamp2, {0x85, 0xF6, 0x75, 0x04, 0xF3, 0x0F, 0x58, 0x07}, Clamp3, Ret})}, 2},
    // 1: dec esi; js 2f; comiss xmm0, xmm1; ja 1b; movaps xmm0, xmm1; jmp 1b; 2:
    {{"a loop", Join({Load2, {0xFF, 0xCE, 0x78, 0x0A, 0x0F, 0x2F, 0xC1, 0x77, 0xF7, 0x0F, 0x28, 0xC1, 0xEB, 0xF2}, Ret})}, 0},
    // ucomiss xmm0, xmm1; jp 1f; je 2f; 1: movaps xmm0, xmm1; 2:
    {{"a move that two branches go to", Join({Load2, {0x0F, 0x2E, 0xC1, 0x7A, 0x02, 0x74, 0x03, 0x0F, 0x28, 0xC1}, Ret})}, 0},
  };

  std::vector<Program> Programs;
  for (const auto& [Program, _] : Cases) {
    Programs.push_back(Program);
  }
  const auto Off = RunAll(Programs, {{CONFIG_BITTESTFOLD, "1"}});
  const auto On = RunAll(Programs, {{CONFIG_BITTESTFOLD, "1"}, {CONFIG_IFCONVERSION, "1"}});
  for (size_t i = 0; i < Programs.size(); ++i) {
    CAPTURE(Programs[i].Name);
    CHECK(Count(On[i].Host, "fcsel") == Cases[i].second);
    CHECK(On[i].Left == Off[i].Left);
  }
}

TEST_CASE("CodegenSwitches - calls of a cloned leaf leave what calls of a shared one do") {
  const auto Inline = GENERATE(CONFIG_INLINECALLS, CONFIG_INLINECALLS_SMALL);
  const auto Fallthrough = GENERATE("0", "1");
  const auto RetElide = GENERATE("0", "1");
  CAPTURE(Inline, Fallthrough, RetElide);

  // call leaf; inc ebx, as often as asked; ret
  const auto Calls = [](int Sites, const Bytes& Leaf) {
    Bytes Code;
    for (int i = Sites; i > 0; --i) {
      Code = Join({Code, {0xE8, static_cast<uint8_t>(7 * i - 4), 0, 0, 0, 0xFF, 0xC3}});
    }
    return Join({Code, {0xC3}, Leaf});
  };
  const Bytes Triple {0x8D, 0x0C, 0x49, 0x01, 0xCB, 0xC3}; // lea ecx, [rcx + rcx*2]; add ebx, ecx; ret
  // mov eax, ecx; and eax, 2; add [rsp], rax; shr ecx, 1. Its ret goes to the inc or past it.
  const Bytes MoveReturn {0x89, 0xC8, 0x83, 0xE0, 0x02, 0x48, 0x01, 0x04, 0x24, 0xD1, 0xE9};
  const Bytes Loop {
    0x83, 0xCE, 0x01,             // 00: or esi, 1
    0xE8, 0x16, 0x00, 0x00, 0x00, // 03: call 1e
    0x89, 0x07,                   // 08: mov [rdi], eax
    0x8D, 0x4C, 0x01, 0x01,       // 0a: lea ecx, [rcx + rax + 1]
    0xE8, 0x0B, 0x00, 0x00, 0x00, // 0e: call 1e
    0x01, 0xC3,                   // 13: add ebx, eax
    0x48, 0x83, 0xC7, 0x04,       // 15: add rdi, 4
    0xFF, 0xCE,                   // 19: dec esi
    0x75, 0xE6,                   // 1b: jne 03
    0xC3,                         // 1d: ret
    0x85, 0xC9,                   // 1e: test ecx, ecx
    0x78, 0x04,                   // 20: js 26
    0x8D, 0x04, 0x49,             // 22: lea eax, [rcx + rcx*2]
    0xC3,                         // 25: ret
    0x89, 0xC8,                   // 26: mov eax, ecx
    0xF7, 0xD8,                   // 28: neg eax
    0xC3,                         // 2a: ret
  };

  // With the blocks that are copies, for FEX_INLINECALLS and for FEX_INLINECALLS_SMALL, which leaves the seventh call alone
  const std::vector<std::pair<Program, std::array<size_t, 2>>> Cases {
    {{"a loop", Loop}, {6, 6}},
    {{"a return address the leaf changes", Calls(3, Join({MoveReturn, {0xC3}}))}, {3, 3}},
    {{"16 instructions", Calls(3, Join({MoveReturn, Bytes(11, 0x90), {0xC3}}))}, {3, 3}},
    {{"17 instructions", Calls(3, Join({MoveReturn, Bytes(12, 0x90), {0xC3}}))}, {0, 0}},
    {{"six calls", Calls(6, Triple)}, {6, 6}},
    {{"seven calls", Calls(7, Triple)}, {0, 6}},
  };

  std::vector<Program> Programs;
  for (const auto& [Program, _] : Cases) {
    Programs.push_back(Program);
  }
  const Options Shared {{Inline, "64"}, {CONFIG_INLINECALLS_FALLTHROUGH, Fallthrough}, {CONFIG_INLINERETELIDE, RetElide}};
  auto Cloned = Shared;
  Cloned.emplace_back(CONFIG_INLINECALLS_CLONELEAF, "1");
  const auto Off = RunAll(Programs, Shared);
  const auto On = RunAll(Programs, Cloned);
  for (size_t i = 0; i < Programs.size(); ++i) {
    CAPTURE(Programs[i].Name);
    CHECK(Off[i].ClonedBlocks == 0);
    CHECK(On[i].ClonedBlocks == Cases[i].second[Inline == CONFIG_INLINECALLS_SMALL]);
    CHECK(On[i].Left == Off[i].Left);
  }
}
