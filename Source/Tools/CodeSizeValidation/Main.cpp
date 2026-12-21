// SPDX-License-Identifier: MIT
#include "DummyHandlers.h"
#include "Common/HostFeatures.h"
#include <FEXCore/Config/Config.h>
#include <FEXCore/Core/Context.h>
#include <FEXCore/Core/DiskCache.h>
#include <FEXCore/Debug/InternalThreadState.h>
#include <FEXCore/fextl/fmt.h>
#include <FEXCore/Utils/Allocator.h>
#include <FEXCore/Utils/File.h>
#include <FEXCore/Utils/FileLoading.h>
#include <FEXCore/Utils/LogManager.h>
#include <FEXCore/Utils/SignalScopeGuards.h>

#include <charconv>
#include <cstdlib>
#include <sys/stat.h>

namespace CodeSize {
class CodeSizeValidation final {
public:
  CodeSizeValidation() {
    constexpr uint64_t Code_start_page = 0x1'0000;

    CodeStart = FEXCore::Allocator::mmap(reinterpret_cast<void*>(Code_start_page), MAX_CODE_SIZE, PROT_READ | PROT_WRITE,
                                         MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (reinterpret_cast<uint64_t>(CodeStart) != Code_start_page) {
      LogMan::Msg::AFmt("Couldn't allocate test region!");
      FEXCore::Allocator::VirtualFree(CodeStart, MAX_CODE_SIZE);
      CodeStart = nullptr;
      return;
    }

    // My fork's probes of guest addresses run above 4 GB, where an address takes three moves as in GW2's image
    // (jdrly/gw2-on-mac#391)
    HighCodeStart = FEXCore::Allocator::mmap(reinterpret_cast<void*>(HIGH_CODE_START), HIGH_CODE_SIZE, PROT_READ | PROT_WRITE,
                                             MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (reinterpret_cast<uint64_t>(HighCodeStart) != HIGH_CODE_START) {
      // Not an assert: without it only the probes are missing, which my fork's runner reports
      LogMan::Msg::EFmt("Couldn't allocate the region above 4 GB!");
      FEXCore::Allocator::VirtualFree(HighCodeStart, HIGH_CODE_SIZE);
      HighCodeStart = nullptr;
    }
  }

  struct InstructionStats {
    uint64_t GuestCodeInstructions {};
    uint64_t HostCodeInstructions {};

    uint64_t HeaderSize {};
    uint64_t TailSize {};
  };

  using CodeLines = fextl::vector<fextl::string>;
  struct InstructionData {
    InstructionStats first;
    CodeLines second;
  };

  bool ParseMessage(const char* Message);

  InstructionData CompileAndGetStats(FEXCore::Context::Context* CTX, FEXCore::Core::InternalThreadState* Thread, const void* Data,
                                     size_t SizeBytes, int32_t MaxInst = -1, bool Above4GB = false) {
    void* Code = Above4GB ? HighCodeStart : CodeStart;
    const size_t CodeSize = Above4GB ? HIGH_CODE_SIZE : MAX_CODE_SIZE;
    if (SizeBytes > CodeSize) {
      LogMan::Msg::AFmt("x86 code too large!");
    }

    {
      auto CodeInvalidationlk = FEXCore::GuardSignalDeferringSection(CTX->GetCodeInvalidationMutex(), Thread);
      CTX->InvalidateCodeBuffersCodeRange(reinterpret_cast<uint64_t>(Code), CodeSize);
      CTX->InvalidateThreadCachedCodeRange(Thread, reinterpret_cast<uint64_t>(Code), CodeSize);
    }

    ClearStats();
    memcpy(Code, Data, SizeBytes);

    if (MaxInst == -1) {
      // Compile the NOP.
      CTX->CompileRIP(Thread, reinterpret_cast<uint64_t>(Code));
    } else {
      CTX->CompileRIPCount(Thread, reinterpret_cast<uint64_t>(Code), MaxInst);
    }
    return CurrentStats;
  }

  // FEX_ABIFLAGS acts in the region the listings' code runs in, not above 4 GB (jdrly/gw2-on-mac#390)
  void SetABIFlagsRange(FEXCore::Context::Context* CTX) const {
    CTX->SetABIFlagsRange(reinterpret_cast<uint64_t>(CodeStart), reinterpret_cast<uint64_t>(CodeStart) + MAX_CODE_SIZE);
  }

  bool InfoPrintingDisabled() const {
    return SetupInfoDisabled;
  }

  void CalculateBaseStats(FEXCore::Context::Context* CTX, FEXCore::Core::InternalThreadState* Thread, bool Is64Bit);
private:
  void ClearStats() {
    CurrentStats = {};
  }

  uint64_t CurrentRIPParse {};
  bool ConsumingDisassembly {};
  bool KeepExit {};
  bool KeepAll {};
  InstructionData CurrentStats {};

  ssize_t HeaderSize {-1};

  void* CodeStart {};
  constexpr static size_t MAX_CODE_SIZE = 512 * 1024 * 1024;
  void* HighCodeStart {};
  constexpr static uint64_t HIGH_CODE_START = 0x7'4000'0000;
  constexpr static size_t HIGH_CODE_SIZE = 0x1'0000;

  bool SetupInfoDisabled {};
};

constexpr std::string_view RIPMessage = "RIP: 0x";
constexpr std::string_view GuestCodeMessage = "Guest Code instructions: ";
constexpr std::string_view DisassembleBeginMessage = "Disassemble Begin";
constexpr std::string_view DisassembleEndMessage = "Disassemble End";
constexpr std::string_view BlowUpMsg = "Blow-up Amt: ";

static std::string_view SanitizeDisassembly(std::string_view Message) {
  auto it = Message.find(" (addr");
  // If it contains an address calculation, strip it out.
  Message = Message.substr(0, it);
  if (Message.find("adrp ") != std::string_view::npos || Message.find("adr ") != std::string_view::npos) {
    Message = Message.substr(0, Message.find(" #"));
  }
  return Message;
}

bool CodeSizeValidation::ParseMessage(const char* Message) {
  // std::string_view doesn't have contains until c++23.
  std::string_view MessageView {Message};
  if (MessageView.find(RIPMessage) != MessageView.npos) {
    // New RIP found
    std::string_view RIPView = std::string_view {Message + RIPMessage.size()};
    std::from_chars(RIPView.data(), RIPView.end(), CurrentRIPParse, 16);
    ClearStats();
    return false;
  }

  if (MessageView.find(GuestCodeMessage) != MessageView.npos) {
    std::string_view CodeSizeView = std::string_view {Message + GuestCodeMessage.size()};
    std::from_chars(CodeSizeView.data(), CodeSizeView.end(), CurrentStats.first.GuestCodeInstructions);
    return false;
  }
  if (MessageView.find(DisassembleBeginMessage) != MessageView.npos) {
    ConsumingDisassembly = true;
    // Just so the output isn't a mess.
    return false;
  }
  if (MessageView.find(DisassembleEndMessage) != MessageView.npos) {
    ConsumingDisassembly = false;
    // Just so the output isn't a mess.

    // Remove the header and tails.
    if (HeaderSize != -1) {
      CurrentStats.second.erase(CurrentStats.second.begin(), CurrentStats.second.begin() + HeaderSize);
    }
    // Find the first `udf #0x420f` and remove everything from that point onward.
    if (!KeepAll) {
      auto EraseBegin = std::find(CurrentStats.second.begin(), CurrentStats.second.end(), "udf #0x420f");
      if (KeepExit) {
        // The other way round: keep only what follows the marker, the instruction's exit (jdrly/gw2-on-mac#343)
        CurrentStats.second.erase(CurrentStats.second.begin(), EraseBegin == CurrentStats.second.end() ? EraseBegin : EraseBegin + 1);
      } else {
        CurrentStats.second.erase(EraseBegin, CurrentStats.second.end());
      }
    }
    CurrentStats.first.HostCodeInstructions = CurrentStats.second.size();
    return false;
  }

  if (MessageView.find(BlowUpMsg) != MessageView.npos) {
    return false;
  }

  if (ConsumingDisassembly) {
    // Currently consuming disassembly. Each line will be a single line of disassembly.
    CurrentStats.second.push_back(fextl::string(SanitizeDisassembly(Message)));
    return false;
  }

  return true;
}

void CodeSizeValidation::CalculateBaseStats(FEXCore::Context::Context* CTX, FEXCore::Core::InternalThreadState* Thread, bool Is64Bit) {
  SetupInfoDisabled = true;

  // Known hardcoded instructions that will generate blocks of particular sizes.
  // NOP will never generate any instructions.
  constexpr static uint8_t NOP[] = {
    0x90,
  };

  // Compile the NOP.
  auto NOPStats = CompileAndGetStats(CTX, Thread, NOP, sizeof(NOP), 1);

  // Expected format.
  // adr x0, #-0x4 (addr 0x7fffe9880054)
  // str x0, [x28, #184]
  // udf #0x420f
  // ldr x0, pc+8 (addr 0x7fffe988006c)
  // blr x0
  // unallocated (Unallocated)
  // udf #0x7fff
  // unallocated (Unallocated)
  // udf #0x0
  //
  // First two lines are the header.
  // Next comes the implementation (0 instruction size for nop).
  // Then comes the `udf #0x420f` which signifies the end of the function.
  // After that is the tail.
  HeaderSize = NOPStats.second.size();
  // My fork's runner reports this line with FEX_ENTRYHEADERLOOKUP off and on (jdrly/gw2-on-mac#162)
  fextl::fmt::print("Block entry: {} instructions:", HeaderSize);
  for (const auto& Line : NOPStats.second) {
    fextl::fmt::print(" [{}]", Line.c_str());
  }
  fextl::fmt::print("\n");

  // My fork's runner reports a return's exit with FEX_RETURNLOOKUPOUTOFLINE off and on (jdrly/gw2-on-mac#343): the
  // return site up to its first ret, then the rest of the unit's code, the moved L1 lookup and the exit linker's address.
  constexpr static uint8_t RET[] = {
    0xc3,
  };
  KeepExit = true;
  auto RETStats = CompileAndGetStats(CTX, Thread, RET, sizeof(RET), 1);
  KeepExit = false;
  const auto& Exit = RETStats.second;
  const auto SiteEnd = std::find_if(Exit.begin(), Exit.end(), [](const fextl::string& Line) { return Line.starts_with("ret"); });
  const size_t Site = SiteEnd == Exit.end() ? 0 : static_cast<size_t>(SiteEnd - Exit.begin()) + 1;
  // Two lines: the rest ends in the exit linker's address, which changes from run to run
  fextl::fmt::print("Return site: {} instructions:", Site);
  for (size_t i = 0; i < Site; ++i) {
    fextl::fmt::print(" [{}]", Exit[i].c_str());
  }
  fextl::fmt::print("\nReturn rest: {} words:", Exit.size() - Site);
  for (size_t i = Site; i < Exit.size(); ++i) {
    fextl::fmt::print(" [{}]", Exit[i].c_str());
  }
  fextl::fmt::print("\n");

  // My fork's runner reports three instructions at an address above 4 GB with FEX_GUESTADDRESSLITERALS off and on
  // (jdrly/gw2-on-mac#391), up to the block's exit: a [rip + ...] load, a direct call's push of its return address,
  // and an add to [rip + ...], which reads and writes the same address.
  if (Is64Bit && HighCodeStart) {
    constexpr static struct {
      const char* Name;
      uint8_t Code[7];
      size_t Size;
    } Probes[] = {
      {"load", {0x48, 0x8b, 0x05, 0x00, 0x01, 0x00, 0x00}, 7}, // mov rax, [rip + 0x100]
      {"call", {0xe8, 0x00, 0x01, 0x00, 0x00}, 5},             // call +0x100
      {"rmw", {0x48, 0x01, 0x05, 0x00, 0x01, 0x00, 0x00}, 7},  // add [rip + 0x100], rax
    };
    for (const auto& Probe : Probes) {
      auto Stats = CompileAndGetStats(CTX, Thread, Probe.Code, Probe.Size, 1, true);
      fextl::fmt::print("Guest address {}: {} instructions:", Probe.Name, Stats.second.size());
      for (const auto& Line : Stats.second) {
        fextl::fmt::print(" [{}]", Line.c_str());
      }
      fextl::fmt::print("\n");
    }
  }

  // My fork's runner reports two inlined single-site leaves under ARM64EC with FEX_INLINECALLS set and
  // FEX_INLINERETELIDE off, on and unset (jdrly/gw2-on-mac#456): a read-only leaf whose return check and miss exit
  // elide while its call-site push stays, and a pointer-writing callee that must keep the full return check.
  if (Is64Bit && getenv("FEX_INLINECALLS")) {
    constexpr static struct {
      const char* Name;
      uint8_t Code[14];
    } InlineProbes[] = {
      // call +6; ret; int3*5; mov eax, [rcx]; ret
      {"safe", {0xe8, 0x06, 0x00, 0x00, 0x00, 0xc3, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0x8b, 0x01, 0xc3}},
      // call +6; ret; int3*5; mov [rcx], eax; ret
      {"write", {0xe8, 0x06, 0x00, 0x00, 0x00, 0xc3, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0x89, 0x01, 0xc3}},
    };
    KeepAll = true;
    for (const auto& Probe : InlineProbes) {
      auto Stats = CompileAndGetStats(CTX, Thread, Probe.Code, sizeof(Probe.Code), 16);
      // JIT.cpp ends every block with an 8-byte SYMBOL_LITERAL_EXITFUNCTION_LINKER pointer (two 32-bit words) whose
      // host address changes across runs; drop those two trailing words so the emitted instructions compare cleanly.
      if (Stats.second.size() >= 2) {
        Stats.second.resize(Stats.second.size() - 2);
      }
      fextl::fmt::print("Inline ret {}: {} instructions:", Probe.Name, Stats.second.size());
      for (const auto& Line : Stats.second) {
        fextl::fmt::print(" [{}]", Line.c_str());
      }
      fextl::fmt::print("\n");
    }
    KeepAll = false;
  }

  // My fork's runner reports three indirect exits with FEX_INDIRECTCALLCACHE off and on (jdrly/gw2-on-mac#394):
  // an indirect call (call rax; nop, 11 -> 6 instructions), a non-indexed memory indirect jump (jmp [rax + 8], 9 -> 4)
  // and a register indirect jump (jmp rax, unchanged at 9).
  if (Is64Bit) {
    constexpr static struct {
      const char* Name;
      uint8_t Code[4];
      size_t Size;
      int32_t MaxInst;
      bool IsCall;
    } Probes[] = {
      {"call", {0xff, 0xd0, 0x90}, 3, 2, true},          // call rax; nop
      {"mem jump", {0xff, 0x60, 0x08}, 3, 1, false},     // jmp qword ptr [rax + 8]
      {"reg jump", {0xff, 0xe0}, 2, 1, false},           // jmp rax
    };
    for (const auto& Probe : Probes) {
      KeepExit = true;
      auto Stats = CompileAndGetStats(CTX, Thread, Probe.Code, Probe.Size, Probe.MaxInst);
      KeepExit = false;
      const auto& Exit = Stats.second;
      size_t Site = 0;
      for (size_t i = 0; i < Exit.size(); ++i) {
        const bool End = Probe.IsCall ? (Exit[i].starts_with("bl ") || Exit[i].starts_with("blr "))
                                      : (Exit[i].starts_with("br ") || (i > 0 && Exit[i].starts_with("b ")));
        if (End) {
          Site = i + 1;
          break;
        }
      }
      fextl::fmt::print("Indirect {}: {} instructions:", Probe.Name, Site);
      for (size_t i = 0; i < Site; ++i) {
        fextl::fmt::print(" [{}]", Exit[i].c_str());
      }
      fextl::fmt::print("\n");
    }

    // My fork's runner reports two APFLG probes with FEX_HOSTFEATURES=disableapflg, enableapflg and unset
    // (jdrly/gw2-on-mac#397): add eax, edx + setp al drops software parity (cnt) and raw PF/AF stores under APFLG,
    // and add eax, -31 + lahf checks the negative-immediate AF path.
    constexpr static struct {
      const char* Name;
      uint8_t Code[6];
      size_t Size;
      int32_t MaxInst;
    } APFLGProbes[] = {
      {"add-setp", {0x01, 0xd0, 0x0f, 0x9a, 0xc0}, 5, 2}, // add eax, edx; setp al
      {"neg-imm", {0x83, 0xc0, 0xe1, 0x9f}, 4, 2},        // add eax, -31; lahf
    };
    for (const auto& Probe : APFLGProbes) {
      auto Stats = CompileAndGetStats(CTX, Thread, Probe.Code, Probe.Size, Probe.MaxInst);
      fextl::fmt::print("APFLG {}: {} instructions:", Probe.Name, Stats.second.size());
      for (const auto& Line : Stats.second) {
        fextl::fmt::print(" [{}]", Line.c_str());
      }
      fextl::fmt::print("\n");
    }
  }

  SetupInfoDisabled = false;
}

static CodeSizeValidation* Validation {};
} // namespace CodeSize

void MsgHandler(LogMan::DebugLevels Level, const char* Message) {
  const char* CharLevel {LogMan::DebugLevelStr(Level)};

  if (Level == LogMan::INFO) {
    // Disassemble information is sent through the Info log level.
    if (!CodeSize::Validation->ParseMessage(Message)) {
      return;
    }
    if (CodeSize::Validation->InfoPrintingDisabled()) {
      return;
    }
  }

  fextl::fmt::print("{} {}\n", CharLevel, Message);
}

void AssertHandler(const char* Message) {
  fextl::fmt::print("A {}\n", Message);

  // make sure buffers are flushed
  fflush(nullptr);
}

struct TestInfo {
  char TestInst[128];
  int64_t ExpectedInstructionCount;
  uint64_t CodeSize;
  uint64_t x86InstCount;
  uint32_t Cookie;
  uint8_t Code[];
};

struct TestHeader {
  uint64_t Bitness;
  uint64_t BinaryCacheVersion;
  uint64_t NumTests {};
  uint64_t EnabledHostFeatures;
  uint64_t DisabledHostFeatures;
  uint64_t EnvironmentVariableCount;
  uint8_t Data[];
};

static void* TestData;
static size_t TestDataSize;
static const TestHeader* TestHeaderData {};
static const TestInfo* TestsStart {};
static fextl::vector<std::pair<std::string_view, std::string_view>> EnvironmentVariables {};

static bool TestInstructions(FEXCore::Context::Context* CTX, FEXCore::Core::InternalThreadState* Thread, const char* UpdatedInstructionCountsPath) {
  LogMan::Msg::IFmt("Compiling code");

  // Tell FEXCore to compile all the instructions upfront.
  const TestInfo* CurrentTest = TestsStart;
  fextl::vector<CodeSize::CodeSizeValidation::InstructionData> TestData {};
  TestData.resize(TestHeaderData->NumTests);
  for (size_t i = 0; i < TestHeaderData->NumTests; ++i) {
    uint64_t CodeRIP = (uint64_t)&CurrentTest->Code[0];
    LogMan::Msg::IFmt("Compiling instruction '{}'", CurrentTest->TestInst);

    TestData[i] =
      CodeSize::Validation->CompileAndGetStats(CTX, Thread, reinterpret_cast<void*>(CodeRIP), CurrentTest->CodeSize, CurrentTest->x86InstCount);

    // Go to the next test.
    CurrentTest = reinterpret_cast<const TestInfo*>(&CurrentTest->Code[CurrentTest->CodeSize]);
  }

  bool TestsPassed {true};

  // Get all the data for the instructions compiled.
  CurrentTest = TestsStart;
  for (size_t i = 0; i < TestHeaderData->NumTests; ++i) {
    // Get the instruction stats.
    const auto INSTStats = &TestData[i];

    LogMan::Msg::IFmt("Testing instruction '{}': {} host instructions", CurrentTest->TestInst, INSTStats->first.HostCodeInstructions);

    // Show the code if the count of instructions changed to something we didn't expect.
    bool ShouldShowCode = INSTStats->first.HostCodeInstructions != CurrentTest->ExpectedInstructionCount;

    if (ShouldShowCode) {
      for (const auto& Line : INSTStats->second) {
        LogMan::Msg::EFmt("\t{}", Line);
      }
    }

    if (INSTStats->first.HostCodeInstructions != CurrentTest->ExpectedInstructionCount) {
      LogMan::Msg::EFmt("Fail: '{}': {} host instructions", CurrentTest->TestInst, INSTStats->first.HostCodeInstructions);
      LogMan::Msg::EFmt("Fail: Test took {} instructions but we expected {} instructions!", INSTStats->first.HostCodeInstructions,
                        CurrentTest->ExpectedInstructionCount);

      // Fail the test if the instruction count has changed at all.
      TestsPassed = false;
    }

    // Go to the next test.
    CurrentTest = reinterpret_cast<const TestInfo*>(&CurrentTest->Code[CurrentTest->CodeSize]);
  }

  auto ExpectedFormatVersion = FEXCore::DiskCache::GetFormatVersion();
  if (TestHeaderData->BinaryCacheVersion != ExpectedFormatVersion) {
    // Disk cache binary version updated but failed to update instcount ci tracking.
    LogMan::Msg::EFmt("Fail: TestHarness binary cache version is '{}' but test json is '{}'", ExpectedFormatVersion,
                      TestHeaderData->BinaryCacheVersion);
    LogMan::Msg::EFmt("Fail: Please run `ninja instcountci_tests ; ninja instcountci_update_tests` and commit with `git commit -m "
                      "\"InstcountCI: Update\"` to update instcount CI files");
    TestsPassed = false;
  }

  if (UpdatedInstructionCountsPath) {
    if (!TestsPassed && TestHeaderData->BinaryCacheVersion == ExpectedFormatVersion) {
      // Binary cache versions matched but instructions mismatched. Need to update the format version.
      // Print a message warning about this otherwise we'll forget about it.
      LogMan::Msg::EFmt("Fail: Excuse me ma'am, sir, or other unworldly being that is running this software.");
      LogMan::Msg::EFmt("Fail: InstcountCI results have changed but the FEXCore::DiskCache::FormatVersion hasn't been updated!");
      LogMan::Msg::EFmt("Fail: This means with your change you are invalidating disk cache entries for everyone. Be sure to know the "
                        "consequences!");
      LogMan::Msg::EFmt("Fail: Please increment that number, recompile everything and rerun `ninja instcountci_tests ; ninja "
                        "instcountci_update_tests`");
      LogMan::Msg::EFmt("Fail: DiskCache version should be incremented from '{}' to '{}'", ExpectedFormatVersion, ExpectedFormatVersion + 1);

      // Unlink the file, to ensure it doesn't update with `instcountci_update_tests`
      unlink(UpdatedInstructionCountsPath);

      return TestsPassed;
    }

    // Unlink the file.
    unlink(UpdatedInstructionCountsPath);

    FEXCore::File::File FD(UpdatedInstructionCountsPath,
                           FEXCore::File::FileModes::WRITE | FEXCore::File::FileModes::CREATE | FEXCore::File::FileModes::TRUNCATE);

    if (!FD.IsValid()) {
      // If we couldn't open the file then early exit this.
      LogMan::Msg::EFmt("Couldn't open {} for updating instruction counts", UpdatedInstructionCountsPath);
      return TestsPassed;
    }

    FD.Write("{\n", 2);

    FD.Write(fextl::fmt::format("\t\"{}\": {{\n", "Features"));
    FD.Write(fextl::fmt::format("\t\t\"{}\": {}\n", "BinaryCacheVersion", ExpectedFormatVersion));
    FD.Write(fextl::fmt::format("\t}},\n"));

    FD.Write(fextl::fmt::format("\t\"{}\": {{\n", "Instructions"));

    CurrentTest = TestsStart;
    for (size_t i = 0; i < TestHeaderData->NumTests; ++i) {
      // Get the instruction stats.
      const auto INSTStats = &TestData[i];

      FD.Write(fextl::fmt::format("\t\"{}\": {{\n", CurrentTest->TestInst));

      if (INSTStats->first.HostCodeInstructions != CurrentTest->ExpectedInstructionCount) {
        FD.Write(fextl::fmt::format("\t\t\"ExpectedInstructionCount\": {},\n", INSTStats->first.HostCodeInstructions));
      }

      FD.Write(fextl::fmt::format("\t\t\"ExpectedArm64ASM\": [\n", INSTStats->first.HostCodeInstructions));
      for (auto it = INSTStats->second.begin(); it != INSTStats->second.end(); ++it) {
        const auto& Line = *it;
        const auto NextIt = it + 1;
        FD.Write(fextl::fmt::format("\t\t\t\"{}\"{}\n", Line, NextIt != INSTStats->second.end() ? "," : ""));
      }
      FD.Write(fextl::fmt::format("\t\t]\n", INSTStats->first.HostCodeInstructions));

      FD.Write(fextl::fmt::format("\t}},\n", CurrentTest->TestInst));

      // Go to the next test.
      CurrentTest = reinterpret_cast<const TestInfo*>(&CurrentTest->Code[CurrentTest->CodeSize]);
    }

    // Print a null member
    FD.Write(fextl::fmt::format("\t\"\": \"\""));

    FD.Write(fextl::fmt::format("\t}}\n"));

    FD.Write("}\n", 2);
  }
  return TestsPassed;
}

bool LoadTests(const char* Path) {
  int FD = open(Path, O_RDONLY | O_CLOEXEC);
  if (FD == -1) {
    return false;
  }

  struct stat buf;
  if (fstat(FD, &buf) == -1) {
    close(FD);
    return false;
  }

  TestDataSize = buf.st_size;
  TestData = FEXCore::Allocator::mmap(nullptr, TestDataSize, PROT_READ, MAP_PRIVATE, FD, 0);
  if (reinterpret_cast<uint64_t>(TestData) == ~0ULL) {
    close(FD);
    return false;
  }

  close(FD);

  TestHeaderData = reinterpret_cast<const TestHeader*>(TestData);

  // Need to walk past the environment variables to get to the actual tests.
  const uint8_t* Data = TestHeaderData->Data;
  for (size_t i = 0; i < TestHeaderData->EnvironmentVariableCount; ++i) {
    // Environment variables are a pair of null terminated strings.
    Data += strlen(reinterpret_cast<const char*>(Data)) + 1;
    Data += strlen(reinterpret_cast<const char*>(Data)) + 1;
  }
  TestsStart = reinterpret_cast<const TestInfo*>(Data);
  return true;
}

namespace {
static const fextl::vector<std::pair<const char*, FEXCore::Config::ConfigOption>> EnvConfigLookup = {{
#define OPT_BASE(type, group, enum, json, default) {"FEX_" #enum, FEXCore::Config::ConfigOption::CONFIG_##enum},
#include <FEXCore/Config/ConfigValues.inl>
}};

// Claims to be a local application config layer
class TestEnvLoader final : public FEXCore::Config::Layer {
public:
  explicit TestEnvLoader()
    : FEXCore::Config::Layer(FEXCore::Config::LayerType::LAYER_LOCAL_APP) {
    Load();
  }

  void Load() override {
    fextl::unordered_map<std::string_view, std::string> EnvMap;
    const uint8_t* Data = TestHeaderData->Data;
    for (size_t i = 0; i < TestHeaderData->EnvironmentVariableCount; ++i) {
      // Environment variables are a pair of null terminated strings.
      const std::string_view Key = reinterpret_cast<const char*>(Data);
      Data += strlen(reinterpret_cast<const char*>(Data)) + 1;

      const std::string_view Value_View = reinterpret_cast<const char*>(Data);
      Data += strlen(reinterpret_cast<const char*>(Data)) + 1;
      std::optional<fextl::string> Value;

#define ENVLOADER
#include <FEXCore/Config/ConfigOptions.inl>

      if (Value) {
        EnvMap.insert_or_assign(Key, *Value);
      } else {
        EnvMap.insert_or_assign(Key, Value_View);
      }
    }

    auto GetVar = [&](const std::string_view id) -> std::optional<std::string_view> {
      const auto it = EnvMap.find(id);
      if (it == EnvMap.end()) {
        return std::nullopt;
      }

      return it->second;
    };

    for (auto& it : EnvConfigLookup) {
      if (auto Value = GetVar(it.first); Value) {
#define OPT_BASE(type, group, enum, json, default) // Nothing
#define OPT_STRARRAY(group, enum, json, default)                        \
  else if (it.second == FEXCore::Config::ConfigOption::CONFIG_##enum) { \
    AppendStrArrayValue(it.second, *Value);                             \
  }

        if (false) {
        }
#include <FEXCore/Config/ConfigValues.inl>
        else {
          Set(it.second, *Value);
        }
      }
    }
  }

private:
  fextl::vector<std::pair<std::string_view, std::string_view>> Env;
};

class SimpleSyscallHandler : public FEXCore::HLE::SyscallHandler, public FEXCore::Allocator::FEXAllocOperators {
public:
  SimpleSyscallHandler() = default;
  void HandleSyscall(FEXCore::Core::CpuStateFrame* Frame) override {
    // Don't do anything
  }

  // These are no-ops implementations of the SyscallHandler API
  std::optional<FEXCore::ExecutableFileSectionInfo>
  LookupExecutableFileSection(FEXCore::Core::InternalThreadState* Thread, uint64_t GuestAddr) override {
    return std::nullopt;
  }

  FEXCore::HLE::ExecutableRangeInfo QueryGuestExecutableRange(FEXCore::Core::InternalThreadState* Thread, uint64_t Address) override {
    // Not writable, the code of most programs is compiled like that
    return {0, UINT64_MAX, false};
  }
};
} // namespace

int main(int argc, char** argv, char** const envp) {
  FEXCore::Allocator::GLIBCScopedFault GLIBFaultScope;

  // Initialize early as the message handlers use it.
  CodeSize::CodeSizeValidation Validation {};
  CodeSize::Validation = &Validation;

  LogMan::Throw::InstallHandler(AssertHandler);
  LogMan::Msg::InstallHandler(MsgHandler);
  FEXCore::Config::Initialize();
  FEXCore::Config::Load();

  if (argc < 2) {
    LogMan::Msg::EFmt("Usage: {} <Test binary> [Changed instruction count.json]", argv[0]);
    return 1;
  }

  if (!LoadTests(argv[1])) {
    LogMan::Msg::EFmt("Couldn't load tests from {}", argv[1]);
    return 1;
  }

  FEXCore::Config::AddLayer(fextl::make_unique<TestEnvLoader>());
  FEXCore::Config::ReloadMetaLayer();

  // Setup configurations that this tool needs
  // Maximum one instruction.
  FEXCore::Config::Set(FEXCore::Config::CONFIG_MAXINST, "1");
  // Enable block disassembly.
  FEXCore::Config::Set(
    FEXCore::Config::CONFIG_DISASSEMBLE,
    fextl::fmt::format("{}", static_cast<uint64_t>(FEXCore::Config::Disassemble::BLOCKS | FEXCore::Config::Disassemble::STATS)));
  // Choose bitness.
  FEXCore::Config::Set(FEXCore::Config::CONFIG_IS64BIT_MODE, TestHeaderData->Bitness == 64 ? "1" : "0");
  // Disable telemetry, it can affect instruction counts.
  FEXCore::Config::Set(FEXCore::Config::CONFIG_DISABLETELEMETRY, "1");
  // Disable vixl simulator indirect calls as it can affect instruction counts.
  FEXCore::Config::Set(FEXCore::Config::CONFIG_DISABLE_VIXL_INDIRECT_RUNTIME_CALLS, "1");

  FEXCore::Config::Set(FEXCore::Config::CONFIG_TSOENABLED, "0");

  // This tool reads no environment: my fork's runner runs the listings once more with this set (jdrly/gw2-on-mac#162)
  if (const char* EntryHeaderLookup = getenv("FEX_ENTRYHEADERLOOKUP")) {
    FEXCore::Config::Set(FEXCore::Config::CONFIG_ENTRYHEADERLOOKUP, EntryHeaderLookup);
  }
  // and the return with this set (jdrly/gw2-on-mac#343)
  if (const char* ReturnLookupOutOfLine = getenv("FEX_RETURNLOOKUPOUTOFLINE")) {
    FEXCore::Config::Set(FEXCore::Config::CONFIG_RETURNLOOKUPOUTOFLINE, ReturnLookupOutOfLine);
  }
  // and the guest address probes with this set (jdrly/gw2-on-mac#391)
  if (const char* GuestAddressLiterals = getenv("FEX_GUESTADDRESSLITERALS")) {
    FEXCore::Config::Set(FEXCore::Config::CONFIG_GUESTADDRESSLITERALS, GuestAddressLiterals);
  }
  // and my hot-code harness with this set (jdrly/gw2-on-mac#395): the listings set it in their Env
  if (const char* FoldBranchPastMarkers = getenv("FEX_FOLDBRANCHPASTMARKERS")) {
    FEXCore::Config::Set(FEXCore::Config::CONFIG_FOLDBRANCHPASTMARKERS, FoldBranchPastMarkers);
  }
  // and my hot-code harness with this set (jdrly/gw2-on-mac#390): the listings set it in their Env
  if (const char* ABIFlags = getenv("FEX_ABIFLAGS")) {
    FEXCore::Config::Set(FEXCore::Config::CONFIG_ABIFLAGS, *FEXCore::Config::Handler::ABIFlagsHandler(ABIFlags));
  }
  // and my hot-code harness with this set (jdrly/gw2-on-mac#393): the listings set it in their Env
  if (const char* MemCpyTail = getenv("FEX_MEMCPYTAIL")) {
    FEXCore::Config::Set(FEXCore::Config::CONFIG_MEMCPYTAIL, MemCpyTail);
  }
  // and my hot-code harness with this set (jdrly/gw2-on-mac#454): the listings set it in their Env
  if (const char* BitTestFold = getenv("FEX_BITTESTFOLD")) {
    FEXCore::Config::Set(FEXCore::Config::CONFIG_BITTESTFOLD, BitTestFold);
  }
  // and my hot-code harness with this set (jdrly/gw2-on-mac#455): the listings set it in their Env
  if (const char* CopyProp = getenv("FEX_COPYPROP")) {
    FEXCore::Config::Set(FEXCore::Config::CONFIG_COPYPROP, CopyProp);
  }
  // and the inline ret-elide probes with these set (jdrly/gw2-on-mac#456)
  if (const char* InlineCalls = getenv("FEX_INLINECALLS")) {
    FEXCore::Config::Set(FEXCore::Config::CONFIG_INLINECALLS, InlineCalls);
  }
  if (const char* InlineRetElide = getenv("FEX_INLINERETELIDE")) {
    FEXCore::Config::Set(FEXCore::Config::CONFIG_INLINERETELIDE, InlineRetElide);
  }
  // and the indirect call cache probes with this set (jdrly/gw2-on-mac#394)
  if (const char* IndirectCallCache = getenv("FEX_INDIRECTCALLCACHE")) {
    FEXCore::Config::Set(FEXCore::Config::CONFIG_INDIRECTCALLCACHE, IndirectCallCache);
  }

  // Host feature override. Only supports overriding SVE width.
  enum HostFeatures {
    FEATURE_SVE128 = (1U << 0),
    FEATURE_SVE256 = (1U << 1),
    FEATURE_CLZERO = (1U << 2),
    FEATURE_RNG = (1U << 3),
    FEATURE_FCMA = (1U << 4),
    FEATURE_CSSC = (1U << 5),
    FEATURE_AFP = (1U << 6),
    FEATURE_RPRES = (1U << 7),
    FEATURE_FLAGM = (1U << 8),
    FEATURE_FLAGM2 = (1U << 9),
    FEATURE_CRYPTO = (1U << 10),
    FEATURE_AES256 = (1U << 11),
    FEATURE_SVEBITPERM = (1U << 12),
    FEATURE_TSO = (1U << 13),
    FEATURE_LRCPC = (1U << 14),
    FEATURE_LRCPC2 = (1U << 15),
    FEATURE_FRINTTS = (1U << 16),
    FEATURE_MOPS = (1U << 17),
    FEATURE_I8MM = (1U << 18),
    FEATURE_DOTPROD = (1U << 19),
    FEATURE_BF16 = (1U << 20),
    FEATURE_TPIDRRO = (1U << 21),
    FEATURE_SVE2_1 = (1U << 22),
  };

  uint64_t SVEWidth = 0;
  uint64_t HostFeatureControl {};
  if (TestHeaderData->EnabledHostFeatures & FEATURE_SVE128) {
    HostFeatureControl |= static_cast<uint64_t>(FEXCore::Config::HostFeatures::ENABLESVE);
    SVEWidth = 128;
  }
  if (TestHeaderData->EnabledHostFeatures & FEATURE_SVE256) {
    SVEWidth = 256;
  }
  if (TestHeaderData->EnabledHostFeatures & FEATURE_CLZERO) {
    HostFeatureControl |= static_cast<uint64_t>(FEXCore::Config::HostFeatures::ENABLECLZERO);
  }
  if (TestHeaderData->EnabledHostFeatures & FEATURE_RNG) {
    HostFeatureControl |= static_cast<uint64_t>(FEXCore::Config::HostFeatures::ENABLERNG);
  }
  if (TestHeaderData->EnabledHostFeatures & FEATURE_FCMA) {
    HostFeatureControl |= static_cast<uint64_t>(FEXCore::Config::HostFeatures::ENABLEFCMA);
  }
  if (TestHeaderData->EnabledHostFeatures & FEATURE_CSSC) {
    HostFeatureControl |= static_cast<uint64_t>(FEXCore::Config::HostFeatures::ENABLECSSC);
  }
  if (TestHeaderData->EnabledHostFeatures & FEATURE_AFP) {
    HostFeatureControl |= static_cast<uint64_t>(FEXCore::Config::HostFeatures::ENABLEAFP);
  }
  if (TestHeaderData->EnabledHostFeatures & FEATURE_RPRES) {
    HostFeatureControl |= static_cast<uint64_t>(FEXCore::Config::HostFeatures::ENABLERPRES);
  }
  if (TestHeaderData->EnabledHostFeatures & FEATURE_FLAGM) {
    HostFeatureControl |= static_cast<uint64_t>(FEXCore::Config::HostFeatures::ENABLEFLAGM);
  }
  if (TestHeaderData->EnabledHostFeatures & FEATURE_FLAGM2) {
    HostFeatureControl |= static_cast<uint64_t>(FEXCore::Config::HostFeatures::ENABLEFLAGM2);
  }
  if (TestHeaderData->EnabledHostFeatures & FEATURE_CRYPTO) {
    HostFeatureControl |= static_cast<uint64_t>(FEXCore::Config::HostFeatures::ENABLECRYPTO);
  }
  if (TestHeaderData->EnabledHostFeatures & FEATURE_SVEBITPERM) {
    HostFeatureControl |= static_cast<uint64_t>(FEXCore::Config::HostFeatures::ENABLESVEBITPERM);
  }
  if (TestHeaderData->EnabledHostFeatures & FEATURE_LRCPC) {
    HostFeatureControl |= static_cast<uint64_t>(FEXCore::Config::HostFeatures::ENABLELRCPC);
  }
  if (TestHeaderData->EnabledHostFeatures & FEATURE_LRCPC2) {
    HostFeatureControl |= static_cast<uint64_t>(FEXCore::Config::HostFeatures::ENABLELRCPC2);
  }
  if (TestHeaderData->EnabledHostFeatures & FEATURE_FRINTTS) {
    HostFeatureControl |= static_cast<uint64_t>(FEXCore::Config::HostFeatures::ENABLEFRINTTS);
  }
  if (TestHeaderData->EnabledHostFeatures & FEATURE_MOPS) {
    HostFeatureControl |= static_cast<uint64_t>(FEXCore::Config::HostFeatures::ENABLEMOPS);
  }
  if (TestHeaderData->EnabledHostFeatures & FEATURE_I8MM) {
    HostFeatureControl |= static_cast<uint64_t>(FEXCore::Config::HostFeatures::ENABLEI8MM);
  }
  if (TestHeaderData->EnabledHostFeatures & FEATURE_DOTPROD) {
    HostFeatureControl |= static_cast<uint64_t>(FEXCore::Config::HostFeatures::ENABLEDOTPROD);
  }
  if (TestHeaderData->EnabledHostFeatures & FEATURE_BF16) {
    HostFeatureControl |= static_cast<uint64_t>(FEXCore::Config::HostFeatures::ENABLEBF16);
  }
  if (TestHeaderData->EnabledHostFeatures & FEATURE_TPIDRRO) {
    HostFeatureControl |= static_cast<uint64_t>(FEXCore::Config::HostFeatures::ENABLETPIDRRO);
  }
  if (TestHeaderData->EnabledHostFeatures & FEATURE_SVE2_1) {
    HostFeatureControl |= static_cast<uint64_t>(FEXCore::Config::HostFeatures::ENABLESVE2P1);
  }

  if (TestHeaderData->EnabledHostFeatures & FEATURE_TSO) {
    FEXCore::Config::Set(FEXCore::Config::ConfigOption::CONFIG_TSOENABLED, "1");
    FEXCore::Config::Set(FEXCore::Config::ConfigOption::CONFIG_VECTORTSOENABLED, "1");
    FEXCore::Config::Set(FEXCore::Config::ConfigOption::CONFIG_MEMCPYSETTSOENABLED, "1");
  } else {
    // Override the TSO default setting, since TSO is not relevant for most tests
    FEXCore::Config::Set(FEXCore::Config::ConfigOption::CONFIG_TSOENABLED, "0");
  }

  // Always enable ARMv8.1 LSE atomics.
  HostFeatureControl |= static_cast<uint64_t>(FEXCore::Config::HostFeatures::ENABLEATOMICS);

  if (TestHeaderData->DisabledHostFeatures & FEATURE_SVE128) {
    HostFeatureControl |= static_cast<uint64_t>(FEXCore::Config::HostFeatures::DISABLESVE);
  }
  if (TestHeaderData->DisabledHostFeatures & FEATURE_CLZERO) {
    HostFeatureControl |= static_cast<uint64_t>(FEXCore::Config::HostFeatures::DISABLECLZERO);
  }
  if (TestHeaderData->DisabledHostFeatures & FEATURE_RNG) {
    HostFeatureControl |= static_cast<uint64_t>(FEXCore::Config::HostFeatures::DISABLERNG);
  }
  if (TestHeaderData->DisabledHostFeatures & FEATURE_FCMA) {
    HostFeatureControl |= static_cast<uint64_t>(FEXCore::Config::HostFeatures::DISABLEFCMA);
  }
  if (TestHeaderData->DisabledHostFeatures & FEATURE_CSSC) {
    HostFeatureControl |= static_cast<uint64_t>(FEXCore::Config::HostFeatures::DISABLECSSC);
  }
  if (TestHeaderData->DisabledHostFeatures & FEATURE_AFP) {
    HostFeatureControl |= static_cast<uint64_t>(FEXCore::Config::HostFeatures::DISABLEAFP);
  }
  if (TestHeaderData->DisabledHostFeatures & FEATURE_RPRES) {
    HostFeatureControl |= static_cast<uint64_t>(FEXCore::Config::HostFeatures::DISABLERPRES);
  }
  if (TestHeaderData->DisabledHostFeatures & FEATURE_FLAGM) {
    HostFeatureControl |= static_cast<uint64_t>(FEXCore::Config::HostFeatures::DISABLEFLAGM);
  }
  if (TestHeaderData->DisabledHostFeatures & FEATURE_FLAGM2) {
    HostFeatureControl |= static_cast<uint64_t>(FEXCore::Config::HostFeatures::DISABLEFLAGM2);
  }
  if (TestHeaderData->DisabledHostFeatures & FEATURE_CRYPTO) {
    HostFeatureControl |= static_cast<uint64_t>(FEXCore::Config::HostFeatures::DISABLECRYPTO);
  }
  if (TestHeaderData->DisabledHostFeatures & FEATURE_SVEBITPERM) {
    HostFeatureControl |= static_cast<uint64_t>(FEXCore::Config::HostFeatures::DISABLESVEBITPERM);
  }
  if (TestHeaderData->DisabledHostFeatures & FEATURE_LRCPC) {
    HostFeatureControl |= static_cast<uint64_t>(FEXCore::Config::HostFeatures::DISABLELRCPC);
  }
  if (TestHeaderData->DisabledHostFeatures & FEATURE_LRCPC2) {
    HostFeatureControl |= static_cast<uint64_t>(FEXCore::Config::HostFeatures::DISABLELRCPC2);
  }
  if (TestHeaderData->DisabledHostFeatures & FEATURE_FRINTTS) {
    HostFeatureControl |= static_cast<uint64_t>(FEXCore::Config::HostFeatures::DISABLEFRINTTS);
  }
  if (TestHeaderData->DisabledHostFeatures & FEATURE_MOPS) {
    HostFeatureControl |= static_cast<uint64_t>(FEXCore::Config::HostFeatures::DISABLEMOPS);
  }
  if (TestHeaderData->DisabledHostFeatures & FEATURE_I8MM) {
    HostFeatureControl |= static_cast<uint64_t>(FEXCore::Config::HostFeatures::DISABLEI8MM);
  }
  if (TestHeaderData->DisabledHostFeatures & FEATURE_DOTPROD) {
    HostFeatureControl |= static_cast<uint64_t>(FEXCore::Config::HostFeatures::DISABLEDOTPROD);
  }
  if (TestHeaderData->DisabledHostFeatures & FEATURE_BF16) {
    HostFeatureControl |= static_cast<uint64_t>(FEXCore::Config::HostFeatures::DISABLEBF16);
  }
  if (TestHeaderData->DisabledHostFeatures & FEATURE_TPIDRRO) {
    HostFeatureControl |= static_cast<uint64_t>(FEXCore::Config::HostFeatures::DISABLETPIDRRO);
  }
  if (TestHeaderData->DisabledHostFeatures & FEATURE_SVE2_1) {
    HostFeatureControl |= static_cast<uint64_t>(FEXCore::Config::HostFeatures::DISABLESVE2P1);
  }

  if (TestHeaderData->DisabledHostFeatures & FEATURE_TSO) {
    FEXCore::Config::Set(FEXCore::Config::ConfigOption::CONFIG_TSOENABLED, "0");
    FEXCore::Config::Set(FEXCore::Config::ConfigOption::CONFIG_VECTORTSOENABLED, "0");
    FEXCore::Config::Set(FEXCore::Config::ConfigOption::CONFIG_MEMCPYSETTSOENABLED, "0");
  }

  // Always enable preserve_all abi.
  HostFeatureControl |= static_cast<uint64_t>(FEXCore::Config::HostFeatures::ENABLEPRESERVEALLABI);

  // Capture APFLG opt-in from FEX_HOSTFEATURES directly: this tool does not load environment variables into
  // FEXCore::Config (jdrly/gw2-on-mac#397). CodeSizeValidation only compiles and disassembles code; it never executes it.
  bool EnvEnableAPFLG = false;
  bool EnvDisableAPFLG = false;
  if (const char* EnvHostFeatures = getenv("FEX_HOSTFEATURES")) {
    const std::string_view View {EnvHostFeatures};
    EnvEnableAPFLG = View.find("enableapflg") != std::string_view::npos;
    EnvDisableAPFLG = View.find("disableapflg") != std::string_view::npos;
  }

  FEXCore::Config::Set(FEXCore::Config::CONFIG_HOSTFEATURES, fextl::fmt::format("{}", HostFeatureControl));
  FEXCore::Config::Set(FEXCore::Config::CONFIG_FORCESVEWIDTH, fextl::fmt::format("{}", SVEWidth));

  // Create FEXCore context.
  fextl::unique_ptr<FEXCore::Context::Context> CTX;
  {
    auto HostFeatures = FEX::FetchHostFeatures(TestHeaderData->Bitness == 64);
    HostFeatures.IsInstCountCI = true;
    if (EnvEnableAPFLG && !EnvDisableAPFLG && HostFeatures.SupportsFlagM) {
      HostFeatures.SupportsAPFLG = true;
    }
    if (TestHeaderData->Bitness == 64 && getenv("FEX_INLINECALLS")) {
      HostFeatures.ProcessFeatures.HostType = FEXCore::HostFeatures::HostTypeEnum::Arm64ec;
    }
    CTX = FEXCore::Context::Context::CreateNewContext(HostFeatures);
  }

  auto SignalDelegation = FEX::DummyHandlers::CreateSignalDelegator();
  auto SyscallHandler = fextl::make_unique<SimpleSyscallHandler>();

  CTX->SetSignalDelegator(SignalDelegation.get());
  CTX->SetSyscallHandler(SyscallHandler.get());
  if (!CTX->InitCore()) {
    return -1;
  }
  CodeSize::Validation->SetABIFlagsRange(CTX.get());
  auto ParentThread = CTX->CreateThread();

  // GDT data
  FEXCore::Core::CPUState::gdt_segment gdt[32] {};

  {
    auto Frame = ParentThread->CurrentFrame;
    // GDT and LDT are tracked per thread.
    Frame->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = &gdt[0];
    // TODO: LDTs are currently unsupported, mirror them to GDT.
    Frame->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = &gdt[0];

    // Default code segment indexes match the numbers that the Linux kernel uses.
    Frame->State.cs_idx = FEXCore::Core::CPUState::DEFAULT_USER_CS << 3;
    auto GDT = FEXCore::Core::CPUState::GetSegmentFromIndex(Frame->State, Frame->State.cs_idx);
    FEXCore::Core::CPUState::SetGDTBase(GDT, 0);
    FEXCore::Core::CPUState::SetGDTLimit(GDT, 0xF'FFFFU);
    Frame->State.cs_cached =
      FEXCore::Core::CPUState::CalculateGDTBase(*FEXCore::Core::CPUState::GetSegmentFromIndex(Frame->State, Frame->State.cs_idx));

    if (TestHeaderData->Bitness == 64) {
      GDT->L = 1; // L = Long Mode = 64-bit
      GDT->D = 0; // D = Default Operand SIze = Reserved
    } else {
      GDT->L = 0; // L = Long Mode = 32-bit
      GDT->D = 1; // D = Default Operand Size = 32-bit
    }
  }

  // Calculate the base stats for instruction testing.
  CodeSize::Validation->CalculateBaseStats(CTX.get(), ParentThread, TestHeaderData->Bitness == 64);

  // Test all the instructions.
  auto Result = TestInstructions(CTX.get(), ParentThread, argc >= 2 ? argv[2] : nullptr) ? 0 : 1;
  CTX->DestroyThread(ParentThread);

  FEXCore::Allocator::VirtualFree(TestData, TestDataSize);
  return Result;
}
