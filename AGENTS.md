# jdrly/FEX

This is my fork of FEX for two games on my Apple Silicon Mac, Guild Wars 2 (Steam, `Gw2-64.exe`)
and Star Wars: The Old Republic. They run in Mach9's arm64 Wine engine, where FEX translates all of
their x86_64 code. GW2 on Mac and SWTOR on Mac share the one branch and each pins its own commit of it,
so a change for one game may not change what the other runs (`docs/gw2/adr/0028`).
I base the fork on athei/FEX at `76c130ef883`, the commit Mach9 v0.9.2 was built from.
My previous bases were `3864e67caf0` for 0.9.0, `a51beb137fe` for 0.8.1, `7cfbcc683c8` for 0.7.0,
`597e7ccbedd` for 0.4.0 and `9d4fa4b46b1` for 0.3.1.

Its patches are written with AI. That is allowed here and nowhere upstream.

## Nothing goes upstream

FEX's own `AGENTS.md` and `CLAUDE.md` said "AI must not be used to generate code for
contributions to this project". That is FEX's rule for what it accepts. This fork contributes
nothing, so the rule doesn't stop work here. What it does mean:

- Nothing from this fork ever goes to FEX-Emu/FEX or athei/FEX. No pull request, no issue, no
  comment, no discussion, not even a finding. If something here looks worth telling them, tell me
  and stop there.
- FEX's `CONTRIBUTING.md` still describes FEX's code. Its process is for FEX-Emu/FEX.

## Branches and tags

- `gw2-on-mac` is the default branch and the only one with my commits. Work branches off it as
  `<type>/<issue>-<short-description>` and comes back through a pull request. Nobody pushes to
  it directly.
- `macos-patched` and `main` mirror athei/FEX and get nothing of mine.
- The fork has exactly athei/FEX's tags, plus lightweight tags of mine that name an engine's
  commit (`engine-0.3.1` is `9d4fa4b46b1`, `engine-0.4.0` is `597e7ccbedd`, `engine-0.7.0` is
  `7cfbcc683c8`, `engine-0.8.1` is `a51beb137fe`, `engine-0.9.0` is `3864e67caf0`, `engine-0.9.2` is
  `76c130ef883`). I never make an annotated tag here. `git describe --abbrev=7` goes into every
  built file (`CMakeLists.txt`, `GIT_DESCRIBE_STRING`) and it reads annotated tags only, so an
  annotated tag of mine would change the build. No tag of FEX-Emu/FEX is ever fetched into the fork
  either. I check that `git describe --abbrev=7 76c130ef883` gives the engine's
  `FEX-2610-431-g76c130e`.
- The fork moves to a new athei commit only when my app moves to the Mach9 engine built from
  it. I repeat the baseline against that engine's files. I merge an
  engine move without squashing so the pinned commit stays reachable.

## Issues, commits and pull requests

- Issues are off here. The work is tracked in jdrly/gw2-on-mac with the label `area:fex`.
- Titles read `Context: Actionable result`. The issue, the pull request and the squash commit
  have the same title.
- Commit messages are in English, in the imperative. The body says why, with evidence, and says
  that an AI agent wrote the change.
- Every change to what FEX does sits behind a `FEX_*` option that is off by default. It is an
  entry in `FEXCore/Source/Interface/Config/Config.json.in`, so a rule in my app can set it for
  one program. It stays off by default, and each app turns it on for its game's executable, unless it
  is verified in every active ARM64 game. `FEX_DISPATCHERL1LOOKUP` and `FEX_ENTRYHEADERLOOKUP` are the
  two that are on (`docs/gw2/adr/0008-an-option-that-won-in-play-becomes-the-default.md`). Exception:
  upstream `athei/FEX` backports with zero code-generation churn (`FormatVersion` and
  `InstructionCountCI` unchanged) that the next engine base will bring may land without a new `FEX_*`
  switch (ADR 0008, amended 2027-01-02; matching `upstream-shufps` / #381 in `SERIES.md`).
- I can set `FEX_INLINECALLS_FALLTHROUGH=1` with `FEX_INLINECALLS` or `FEX_INLINECALLS_SMALL`
  to lay out all blocks of a single-site inlined callee between its call and continuation, with
  inverted return checks when return elision does not apply. I leave it off by default.
- A change to code generation raises the disk cache's `FormatVersion`
  (`FEXCore/Source/Interface/Core/DiskCache.h`) in my own bump commit, which stays last in the
  branch.
- An agent that didn't write the change reviews it. The pull request merges once that review
  has no open Blocker or High and the `Lint` workflow is green on its head. What needs a Mac was
  tested on mine, or the pull request says that it is pending.
- Lean verification: fix real review findings directly without adding bloated or unjustified
  regression tests, and don't re-run multi-round benchmarks on trivial non-perf follow-up deltas.

## The build

`.github/workflows/lint.yml` runs on every pull request and push. It is free and runs
`.github/gw2/lint.sh`, which runs on my Linux server too. Its second job builds `FEXCore_Tests_NativeLeaf`,
`FEXCore_Tests_SuspendWithoutPoll`, `FEXCore_Tests_APFLG`, `FEXCore_Tests_FoldCFGDispatch`,
`FEXCore_Tests_DroppedBlocks`, `FEXCore_Tests_CodegenSwitches` and `FEXCore_Tests_HotColdSlab` for x86
Linux and runs them in VIXL's simulator. Its third runs the FEXCore tests of `gw2.yml` on an arm64 runner.

`.depot/workflows/gw2.yml` builds and tests on Depot CI, which costs money. Only a dispatch starts it,
for a public release or an archive an app pins (`docs/gw2/adr/0028`), and
`~/.claude/skills/dispatch/groups/mac-ci-guardrails.md` decides whether it may:

    depot ci dispatch --repo jdrly/FEX --workflow gw2.yml --ref gw2-on-mac --input publish=true

`mode=stress` is the stress run, on my word only. `.github/workflows/gw2.yml` is its fallback on
GitHub's runners. An edit goes into both, or `.github/gw2/workflows.py --record` says what differs. No
trigger but `workflow_dispatch` goes into either. FEX's own workflows are gone: they name
self-hosted runners I don't have, and GitHub disabled my Wine fork's workflows once for wasted
compute. The workflow builds the four files Mach9 ships (`libarm64ecfex.dll`, `libwow64fex.dll`,
`libarm64ecfex.so`, `libwow64fex.so`) on the `depot-macos-27` runner the way Mach9 built them, and
checks them against the engine's files:

- the engine's commit, rebuilt, has to match the engine's two DLLs byte for byte apart from
  their link times (llvm-mingw builds them);
- the two `.so` files are byte for byte the engine's only when the build runs on the engine's
  runner and Xcode (`xcode-27`, Xcode 27.3). It runs on macOS 27 with
  Xcode 27.2, on Depot since 2026-12-25 and on GitHub's `xcode-27` image before that. Xcode 27.2's
  clang isn't the engine's, so the `.so` files get a structural gate: the engine's exports, imports, libraries, `minos`,
  segments, sections and functions by name. Which functions differ in their bytes is reported,
  not failed. `RUNNER` and `XCODE_VERSION` at the top of the workflow choose both;
- for a later commit, every object none of whose inputs changed has to be the base build's. That
  build is from the same run, or, for an ordinary work branch, a saved one from the same runner
  image and toolchain.

The scripts it runs are in `.github/gw2/`. With `publish=true` a green run on `gw2-on-mac` publishes
`fex-arm64-<commit>.tar.xz` to the pre-release `arm64-builds`, which keeps the 30 newest and every
commit in `.github/gw2/protected-pins.txt`. When an app starts or stops shipping a build, that list
changes.

What a run tests (`.github/gw2/scope.py`, `docs/gw2/adr/0027`):

- On `gw2-on-mac`, everything.
- On a work branch with an ordinary diff, a short list of the engine cases under my FEX, plus every
  case that sets a `FEX_*` switch its diff touches. `tests/gw2/scope-check.zsh --list [<FEX_* name>...]`
  shows that list. It may use a saved build of the engine's commit, which is compared with the
  engine's files again each time.
- On a work branch that changes `.depot/`, `.github/`, `tests/gw2/` or a submodule, or that the scope
  can't read, everything. One that changes documents only runs lint.
- A new engine case is in the short list unless its label matches `full_only` in
  `tests/gw2/engine.zsh`.

On the paid runners, one run at a time in this repository, and one push per pull request. Never
`gh run rerun` or `depot ci rerun`. `depot ci status <run>` and `depot ci logs <attempt>` show a run.

Development builds and headless tests run on my M5 Max, with `GW2_ON_MAC_CACHE` set to the shared
host cache. Nothing of FEX builds on my Linux server.

- `.github/gw2/fex.zsh build <dist>` builds the checkout it is in. Its header has the paths.
- `tests/gw2/run.zsh` and `engine.zsh` take an engine copy and a prefix under `$GW2_ON_MAC_CACHE/fex/`
  and `GW2_TEST_ALLOW_KILL=1`, a copy for each run. They never run while I play.
- Such a build is never published or pinned.

`Source/Windows/Common/GW2Contract.h` holds every offset in FEX's memory that my Wine fork's
sampler reads (jdrly/wine, `dlls/ntdll/unix/heatprof.h`). If a change moves one, the build
fails and names the constant in jdrly/wine that has to follow.

## Never

- Open anything in FEX-Emu/FEX or athei/FEX.
- Start Steam or the game, or Wine outside `tests/gw2/` on a runner or my Mac.
- Make an annotated tag, or fetch FEX-Emu/FEX's tags.
- Add a workflow or a trigger that costs money, or bring a workflow back from FEX.
