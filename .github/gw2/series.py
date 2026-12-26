#!/usr/bin/env python3
# gw2 (jdrly/gw2-on-mac#690): every commit of the series has a topic in docs/gw2/SERIES.md, by the
# rules my workspace's series-replay.zsh builds it with: a line in series-topics, or path rules that
# place every file it changes. Merges need none.
#
#   series.py [<commit>] [<head>]
#
# Checks the commits from SERIES.md's base to <commit> (default HEAD) and exits 1 when one has no
# topic, or when series-topics names one that isn't there. The commits from there to <head> are a
# pull request's own. The squash gives them another id, so those without a topic are only named: the
# next pull request has to bring the merged commit's line, and until then lint on gw2-on-mac is red.
import fnmatch
import re
import subprocess
import sys


def git(*args):
    return subprocess.run(["git", *args], check=True, capture_output=True, text=True).stdout


def block(text, label):
    m = re.search(rf"^```{label}\n(.*?)^```$", text, re.S | re.M)
    if not m:
        sys.exit(f"::error::SERIES.md has no {label} block")
    return [line.split() for line in m[1].splitlines() if line.strip()]


def main():
    commit, head = (sys.argv[1:] + ["HEAD"])[0], (sys.argv[2:] + [None])[0]
    with open("docs/gw2/SERIES.md") as f:
        text = f.read()
    base = re.search(r"^- Base: athei/FEX `([0-9a-f]{40})`", text, re.M)[1]
    topics = {sha: topic for sha, topic in block(text, "series-topics")}
    globs = [glob for glob, _ in block(text, "series-rules")]

    def unplaced(since, until):
        for sha in git("rev-list", "--reverse", "--no-merges", f"{since}..{until}").split():
            paths = git("diff-tree", "-r", "--no-renames", "--name-only", "--no-commit-id", "-z", sha).split("\0")[:-1]
            if sha not in topics and not all(any(fnmatch.fnmatchcase(p, g) for g in globs) for p in paths):
                yield git("log", "-1", "--format=%H %s", sha).strip()

    missing = list(unplaced(base, commit))
    strangers = sorted(topics.keys() - set(git("rev-list", f"{base}..{head or commit}").split()))
    for line in missing:
        print(f"::error::no topic in docs/gw2/SERIES.md: {line}")
    for sha in strangers:
        print(f"::error::series-topics names a commit that isn't in the series: {sha}")
    for line in unplaced(commit, head) if head else ():
        print(f"::notice::needs a line in docs/gw2/SERIES.md once it is merged: {line}")
    if missing or strangers:
        return 1
    print(f"every commit from {base[:11]} to {git('rev-parse', '--short=11', commit).strip()} has a topic")
    return 0


if __name__ == "__main__":
    sys.exit(main())
