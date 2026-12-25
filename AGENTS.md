# jdrly/FEX

This is my fork of FEX for one game, Guild Wars 2 (Steam, `Gw2-64.exe`), on my Apple Silicon
Mac. The game runs in Mach9's arm64 Wine engine, where FEX translates all of its x86_64 code.
I base the fork on athei/FEX at `a51beb137fe`, the commit Mach9 v0.8.1 was built from.
My previous bases were `7cfbcc683c8` for 0.7.0, `597e7ccbedd` for 0.4.0 and `9d4fa4b46b1` for 0.3.1.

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
  `7cfbcc683c8`, `engine-0.8.1` is `a51beb137fe`). I never make an
  annotated tag here. `git describe --abbrev=7` goes into every built file (`CMakeLists.txt`,
  `GIT_DESCRIBE_STRING`) and it reads annotated tags only, so an annotated tag of mine would
  change the build. No tag of FEX-Emu/FEX is ever fetched into the fork either. I check that
  `git describe --abbrev=7 a51beb137fe` gives the engine's `FEX-2610-397-ga51beb1`.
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
  one program. An option that won in play becomes the default and keeps its off value
  (`docs/gw2/adr/0008-an-option-that-won-in-play-becomes-the-default.md`).
- I can set `FEX_INLINECALLS_FALLTHROUGH=1` with `FEX_INLINECALLS` or `FEX_INLINECALLS_SMALL`
  to lay out all blocks of a single-site inlined callee between its call and continuation, with
  inverted return checks when return elision does not apply. I leave it off by default.
- A change to code generation raises the disk cache's `FormatVersion`
  (`FEXCore/Source/Interface/Core/DiskCache.h`) in my own bump commit, which stays last in the
  branch.
- An agent that didn't write the change reviews it. The pull request merges once that review
  has no open Blocker or High and the `GW2` workflow is green on its head.
- Lean verification: fix real review findings directly without adding bloated or unjustified
  regression tests, and don't re-run multi-round benchmarks on trivial non-perf follow-up deltas.

## The build

`.depot/workflows/gw2.yml` is the workflow that runs, on Depot CI (`docs/gw2/adr/0028`).
`.github/workflows/gw2.yml` is its fallback on GitHub's runners and starts only by hand, for the
stress run. There is no other. FEX's own workflows are gone: they name
self-hosted runners I don't have, and GitHub disabled my Wine fork's workflows once for wasted
compute. Mine builds the four files Mach9 ships (`libarm64ecfex.dll`, `libwow64fex.dll`,
`libarm64ecfex.so`, `libwow64fex.so`) on the `depot-macos-27` runner the way Mach9 built them, and
checks them against the engine's files:

- the engine's commit, rebuilt, has to match the engine's two DLLs byte for byte apart from
  their link times (llvm-mingw builds them);
- the two `.so` files are byte for byte the engine's only when the build runs on the engine's
  runner and Xcode (`macos-26`, Xcode 26.6). It runs on macOS 27 with
  Xcode 27.2, on Depot since 2026-12-25 and on GitHub's `xcode-27` image before that. Xcode 27's
  clang isn't the engine's, so the `.so` files get a structural gate: the engine's exports, imports, libraries, `minos`,
  segments, sections and functions by name. Which functions differ in their bytes is reported,
  not failed. `RUNNER` and `XCODE_VERSION` at the top of the workflow choose both;
- for a later commit, every object none of whose inputs changed has to be the base build's. That
  build is from the same run, or, for an ordinary pull request, a saved one from the same runner
  image and toolchain.

The scripts it runs are in `.github/gw2/`. A push to `gw2-on-mac` publishes
`fex-arm64-<commit>.tar.xz` to the pre-release `arm64-builds`.

What a run tests follows from what changed (`.github/gw2/scope.py`, `docs/gw2/adr/0027`):

- A pull request of documents only (`*.md`, `docs/`) runs lint and nothing else.
- An ordinary pull request runs a short list of the engine cases under my FEX, plus every case that
  sets a `FEX_*` switch its diff touches. `tests/gw2/scope-check.zsh --list [<FEX_* name>...]`
  shows that list. It may use a saved build of the engine's commit, which is compared with the
  engine's files again each time.
- A change to `.depot/`, `.github/`, `tests/gw2/` or a submodule runs everything, and so does anything the
  scope can't read. Every push runs all of FEX's own tests, and all engine cases unless a green
  pull request run ran them all on the same tree. A fast run never counts for that.
- Every night everything runs from an empty compiler cache, and nothing is published. A red
  nightly run is a finding to look at like a red push.
- A new engine case is in the short list unless its label matches `full_only` in
  `tests/gw2/engine.zsh`.

On the runners, one run at a time in this repository (the nightly run aside) and one push per pull request. Never
`gh run rerun` or `depot ci rerun`. `depot ci status <run>` and `depot ci logs <attempt>` show a run.
Nothing of FEX builds on my Mac or on my Linux server.

`Source/Windows/Common/GW2Contract.h` holds every offset in FEX's memory that my Wine fork's
sampler reads (jdrly/wine, `dlls/ntdll/unix/heatprof.h`). If a change moves one, the build
fails and names the constant in jdrly/wine that has to follow.

## Never

- Open anything in FEX-Emu/FEX or athei/FEX.
- Start Wine, Steam or the game outside the runner's own tests.
- Make an annotated tag, or fetch FEX-Emu/FEX's tags.
- Add a workflow, or bring one back from FEX.
