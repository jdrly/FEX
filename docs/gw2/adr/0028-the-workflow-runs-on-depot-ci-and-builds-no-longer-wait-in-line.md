# The workflow runs on Depot CI, and builds no longer wait in line

Decided 2026-12-25. Status: accepted. Amends ADR 0027.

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
