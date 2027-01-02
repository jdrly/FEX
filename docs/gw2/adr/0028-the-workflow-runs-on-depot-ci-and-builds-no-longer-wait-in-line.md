# The workflow runs on Depot CI, and builds no longer wait in line

Decided 2026-12-25. Status: accepted, amended 2026-12-26. Amends ADR 0027.

## Amended 2026-12-26: only a dispatch starts it, and my Mac builds and tests for development

The nightly run of an unchanged commit took about 16 minutes of a Mac, over 200 of my 8,000 plan
minutes a month, and every pull request and push took more. This branch now also serves two games,
GW2 on Mac and SWTOR on Mac, so more of them come. My workspace's ADR 0020 decided the rest
(jdrly/gw2-on-mac#690).

- **Paid CI is for public releases and pinned archives.** Both `gw2.yml` have `workflow_dispatch` and
  no other trigger. `mode=build` builds and tests, `publish=true` on `gw2-on-mac` then also publishes
  the archive, and `mode=stress` is the stress run:

      depot ci dispatch --repo jdrly/FEX --workflow gw2.yml --ref gw2-on-mac --input publish=true

  On `gw2-on-mac` it always runs everything. On a work branch it runs what ADR 0027 has for a pull
  request, and `publish=true` stops it before a Mac starts.
- **Lint is free and runs by itself.** `.github/workflows/lint.yml` runs `.github/gw2/lint.sh` on
  `ubuntu-latest` for every pull request and push: actionlint and shellcheck, the scripts' self-tests,
  that only free jobs start by themselves, that the two `gw2.yml` agree, and that every commit has a
  topic in `SERIES.md`. Since 2026-12-29 it also checks the unixlib's macOS imports against the list the
  patched compare allows, and a second job runs FEXCore test programs in VIXL's simulator.
  Since 2027-01-01 a third runs the five of `gw2.yml`'s core job on GitHub's free arm64 runner.
- **A pinned archive is never pruned.** `arm64-builds` keeps the 30 newest and every commit in
  `.github/gw2/protected-pins.txt`: what an app ships, and what it may roll back to.
- **Two games own this branch.** Neither has a commit of its own here, and each app pins its own
  commit. An option stays off for both unless ADR 0008 allows it, and a change for one game may not
  change what the other runs.
- **My M5 Max builds and tests.** With `GW2_ON_MAC_CACHE` set, `.github/gw2/fex.zsh build` builds the
  checkout it is in, and `tests/gw2/run.zsh` runs headless cases with an engine copy and a prefix under
  `$GW2_ON_MAC_CACHE/fex/`, one run at a time for each copy. It refuses any other place, so it never
  ends a process of an installed engine or of a game I play. Such a build is for testing. What an app
  ships still comes from a dispatched run.

Consequences:

- A regression only the Mac sees is found on my Mac or in the run before a release, not on the pull
  request.
- No run starts from an empty compiler cache any more.
- A full run costs more than one delivery's 200 plan minutes, by the nightly run's time. It needs my
  approval, or the engine stage has to get shorter.
- A commit is merged by squash, so its id exists only afterwards. Lint on `gw2-on-mac` is red after a
  merge whose files the rules in `SERIES.md` don't place, until the next pull request brings its line.

What follows is the decision of 2026-12-25. Its runners and the stress run's rules hold. The job that
proves a full run is gone, since no push looks for it.

## The decision of 2026-12-25

GitHub's `xcode-27` runners take long to be assigned. Depot has a macOS 27 runner with the same
Xcode 27.2. So `.depot/workflows/gw2.yml` runs on pull requests, pushes and nights, and
`.github/workflows/gw2.yml` starts only by hand. The gates, tests and scopes are ADR 0027's.
Four things had to differ:

- **Builds run side by side.** Depot CI accepts `queue: max` and ignores it. Of four runs in
  one group with it, the second and third were cancelled, the same as without it. One waiting job
  per group could cost a push its build, so the build job has no shared group. Publish has one for pushes only.
- **A job is the proof of a full run.** GitHub has no record of a Depot run's steps, only a check
  run for each job. The job "Every engine case ran and passed" needs every other job of a pull
  request's run and a full engine stage, and a push looks for its check run on the head.
- **The stress run doesn't look for other runs.** It did so to leave GitHub's macOS runner to a
  build. Depot gives each job its own.
- **The stress run takes only a published build.** A pull request's build is an artifact in Depot, and
  a job has no token to fetch it.

Depot's images don't set `ImageOS` and `ImageVersion`. The saved build's key and `VERSION` name the
macOS version and build there.

## Alternatives I rejected

- **One group with `cancel-in-progress: false`.** That keeps one waiting build and cancels the one
  before it.
- **No proof, so every push runs every engine case.** It is safe, but it repeats about 15 minutes of
  tests on a tree that passed them.

## Evidence

- jdrly/gw2-on-mac #673. The queue test is Depot runs of 2026-12-25 in jdrly/FEX, "Probe queue".
