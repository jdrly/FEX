# An ordinary pull request runs a short list, and pushes and nights run everything

Decided 2026-12-24. Status: accepted, amended 2026-12-25 and 2026-12-26 by ADR 0028, and 2026-12-29.
Amends ADR 0009.

## Amended 2026-12-29: a full run tests what ships

Both apps now start their game on my FEX with nearly all my switches on, and both install its ARM64EC half
only. So a full run no longer has:

- **The four rerun sets**, 81 of the 202 engine cases. One set takes their place, `ship`: 21 cases with the
  switches of both apps at once. `engine-like` was there because a release ran the engine's own FEX, which
  none does now. GW2 on Mac's sampler still turns `FEX_ENTRYHEADERLOOKUP` off, so `entryfault` and
  `suspfree` keep a case with both lookups off, and so do the core job's `asm-l1lookup-off` and
  `asm-lookup-off`.
- **Three repeats of Mach9's smoke program** with an option at its default, or the same as
  `smoke-tso-keep-log`. That leaves 141 cases.
- **The two broken builds** that tested the compares. `compare.py selftest` changes the engine's files by
  hand for that, and now also runs `patched` on an object that drifted. No run shows any more that the report
  names a changed function from my unstripped DLL.
- **The 32-bit assembly tests**, 262 files in three modes and five passes. The archive still has the WoW64
  half, and the gates against the engine's files still hold it. An app that installs it has to bring these back.
- **The instruction count listings**, 126 files three times. They compile and disassemble, and run nothing. With
  them goes the check that code generation with every switch off is what it was, or that `FormatVersion` moved.
  The CodeSizeValidation probes stay. After a Mach9 move or a change to code generation,
  `ninja instcountci_tests` runs the listings by hand on arm64 Linux.

Since 2026-12-26 no pull request, push or night starts this workflow. A dispatch on a work branch owes
what "an ordinary pull request" does below, and one on `gw2-on-mac` owes what the nightly run did,
with a compiler cache. The smoke-only push and its proof of a full run are gone.

A pull request took 23 to 26 minutes, nearly all of it on the macOS runner. In run 50892358418
the build job took 22:46. 190 s of it went into the build of the engine's commit, which is the
same in every run, and 901 s into the engine test stage. That stage ran 191 cases of 27
programs, many of them under both FEXes and again under four sets of my switches, `counters.exe` four times and
`codebuf.exe` five times. The Linux job ran the 7,734 assembly tests five times. A pull request of
documents built everything for one smoke run.

Reading that workflow I also found a hole. A push skips the engine test stage when a green pull
request run tested its tree. A documents-only pull request's green run counted for that, though it
had run only the smoke program. With a short list for pull requests the hole would be the rule.

So a job `scope` now decides what a run owes, from GitHub's compare of the pull request's base with
its head. The rules are in `.github/gw2/scope.py`, with a self-test that lint runs.

| | lint | engine's commit | engine cases | assembly passes |
|---|---|---|---|---|
| documents only (`*.md`, `docs/`) | yes | no build job | none | no core job |
| an ordinary pull request | yes | a saved build, or built | the short list | `asm`, and what its files call for |
| `.github/`, `tests/gw2/`, a submodule, or a diff I can't read whole | yes | built | all | all |
| a push to `gw2-on-mac` | yes | built | all, or the smoke program after a full green run | all |
| the nightly run, 04:17 UTC | yes | built, from an empty ccache | all | all |

## The saved build of the engine's commit

- Only a push to `gw2-on-mac` and the nightly run save it, as the last step of the build job, after
  every build, compare and test in it passed. Neither ever restores one.
- Its key is the sha256 of `cache.py identity`'s text: the runner and its exact image, macOS,
  Xcode, SDK, clang, llvm-mingw, CMake, ninja, ccache, the engine's commit and release, the gate
  for the `.so` files, and the hashes of the workflow and its scripts. CMake is there because a
  changed compile command makes an object "touched", which would quietly weaken the object compare.
- It holds the four files, the two DLLs before the strip, the baseline report and `record.json`,
  which has each object's sha256. The object compare reads nothing else, so the objects stay out.
- A pull request that restores it checks the identity and the hash of every file, then runs the
  whole baseline compare against the engine's files again. The report has to be the one saved with
  it. Anything else is a miss: the entry is deleted and the engine's commit is built.
- The two broken builds that test the compares run whenever the engine's commit was built. With a
  saved one they don't: the scripts they test are the ones that passed them when it was saved.
- The object compare of a pull request now holds objects of two runners against each other. The
  same tree built in runs 50892358418 and 50896953237 gave the same two `.so` files byte for byte,
  and DLLs that differ in 80 bytes: the version string, the link times and the build id.
- `GW2Contract.h`'s check needs only this commit's build, and runs whenever there is one.

## The short list

`GW2_SCOPE=fast` in `tests/gw2/engine.zsh`. It leaves out, by label: the four rerun sets (`dev`,
`engine-like`, `inline`, `suspfree`), all but one run of `counters.exe` and `codebuf.exe`,
`tsoqueue.exe`, the repeats of Mach9's smoke program, and `hang`, which tests `run.zsh`'s own time
limit and took 56 s. 71 of the 191 cases stay, with each program's plain case and each switch's own.
A new case is in the list unless its label matches.

- Every case that sets a `FEX_*` switch the diff touches runs too. A switch is touched when its
  name is in a changed line or the lines around it, in any spelling the sources use. In the two
  files that list the options only the changed lines count, and FEX's own tests don't count.
- It runs under my FEX only. The engine's FEX is the same file in every run, and a pull request that
  changes a program has the full scope. That pass took about 100 s.
- The long lane also takes `apflg.exe` and `avx.exe`, so both lanes take about as long.
- `tests/gw2/scope-check.zsh` runs the real `engine.zsh` and `cases.zsh` beside a stand-in for
  `run.zsh` and checks what each scope and lane runs. The build job runs it when these files can
  have changed.

## The assembly passes

`asm`, the instruction counts, FEXCore's API tests and every CodeSizeValidation probe always run.
A pull request that changes `FEXCore/Source/Interface/Core` or `IR` also runs `asm-cuts`. One that
changes a file the inliner is in, or touches an inlining switch, runs `asm-inline` too. The two
passes with a lookup off run when that lookup's switch is touched. `IR` is new here: the passes
that fold branches and copies are in it, and the rule in ADR 0009 missed them.

## Consequences

- A push skips the engine cases only when the pull request's run has a successful step "Every engine
  case ran and passed", read from GitHub's record of that run. Fast and documents-only runs don't
  have it, and neither does any run from before this change. So the push that merges an ordinary
  pull request takes about as long as a pull request did, and that is where the rest of the cases
  run. A regression only they see is then on `gw2-on-mac`, and that push publishes nothing.
- From run 50892358418's times I expect an ordinary pull request's build job at about 8 minutes, and
  about 9.5 for one that touches as many switches as pull request #55. These are estimates. A pull
  request that changes the tests, which most new switches do, takes as long as before.
- The first pull requests after a new runner image, Homebrew version or change to the workflow
  build the engine's commit themselves, until a push or the nightly run saves one.
- Pushes and nightly runs each have a concurrency group of their own, so none is cancelled. The
  macOS build and Publish run one at a time with `queue: max`. Before, a third waiting build took
  the second's place, which could have been a push.
- The nightly run takes one macOS build a night. A pull request that comes meanwhile waits for it.
- GitHub turns a scheduled workflow off after 60 days without activity in the repository. Pull
  requests don't notice: they would build the engine's commit themselves.

## Alternatives I rejected

- **Pull requests save the build too.** GitHub would keep it to that pull request, but then an entry
  is only as good as the workflow of an earlier push to it. A saved build comes from
  `gw2-on-mac`.
- **An artifact as the proof of a full run.** The run's own list of steps says the same, isn't gone
  after 7 days, and needs no upload.
- **A list of the cases a pull request runs.** A new case that nobody adds to it would run on pushes
  only. With a list of what stays out, forgetting costs a few seconds.
- **The switches from the option list alone.** Every pull request that adds an option would touch its
  neighbours, and those are in the four sets.
- **A second macOS job for the tests.** ADR 0007 has the reasons.

## Evidence

- jdrly/gw2-on-mac #572, with the audit of the last 15 runs of 2026-12-24.
- Run 50892358418 (pull request #56) for the times, and its `engine-tests` artifact's file times
  for each case.
- `scope.py` on pull requests #20, #45, #50, #52, #53, #55 and #56. #20 is documents only, #55 has
  the short list and seven switches, and the others change the tests or the workflow.
- No run on GitHub yet: this was written before the pull request's first.
