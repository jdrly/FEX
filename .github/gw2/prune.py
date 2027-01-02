#!/usr/bin/env python3
# gw2 (jdrly/gw2-on-mac#690): which archives Publish deletes from arm64-builds. It deletes nothing
# itself.
#
#   prune.py <protected-pins.txt> <assets
#   prune.py selftest
#
# stdin has a line "<created_at>\t<id>\t<name>" for each asset of the release. Prints
# "<id>\t<name>" for each fex-arm64-<sha>.tar.xz that is neither among the 30 newest nor of a commit
# in the pins file, one full sha a line with # comments. Exits 1 and prints nothing when the pins
# file names no commit or anything can't be read.
import re
import sys

KEEP = 30


def pins_of(text):
    pins = set()
    for n, line in enumerate(text.splitlines(), 1):
        line = line.partition("#")[0].strip()
        if not line:
            continue
        if not re.fullmatch(r"[0-9a-f]{40}", line):
            raise ValueError(f"line {n} of the pins isn't a full commit id: {line}")
        pins.add(line)
    if not pins:
        raise ValueError("the pins file names no commit")
    return pins


def doomed(pins, listing):
    archives = []
    for line in listing.splitlines():
        created, asset, name = line.split("\t")
        m = re.fullmatch(r"fex-arm64-([0-9a-f]{40})\.tar\.xz", name)
        if m:
            archives.append((created, asset, name, m[1]))
    archives.sort(reverse=True)
    return [(asset, name) for _, asset, name, sha in archives[KEEP:] if sha not in pins]


def selftest():
    shas = [f"{n:040x}" for n in range(40)]
    assets = [f"2026-12-{n // 24 + 1:02}T{n % 24:02}:00:00Z\t{n}\tfex-arm64-{sha}.tar.xz" for n, sha in enumerate(shas)]
    other = "2020-01-01T00:00:00Z\t99\tnotes.txt"

    def ids(pins, lines):
        return [int(asset) for asset, _ in doomed(pins_of(pins), "\n".join(lines))]

    def refused(pins, lines=()):
        try:
            ids(pins, lines)
        except ValueError:
            return True
        return False

    checks = {
        "all but the 30 newest go, whatever the order": ids(shas[39], assets[::-1]) == ids(shas[39], assets) == list(range(9, -1, -1)),
        "a pin outside the 30 newest stays": ids(f"# a\n{shas[0]}\n\n{shas[4]} # b\n", assets) == [9, 8, 7, 6, 5, 3, 2, 1],
        "another file is never deleted": 99 not in ids(shas[39], [*assets, other]),
        "30 archives are all kept": ids(shas[39], assets[:30]) == [],
        "a short sha is refused": refused(f"{shas[0]}\nea432e9c3324\n"),
        "an empty pins file is refused": refused("# nothing\n"),
        "a line that isn't an asset is refused": refused(shas[0], ["no tabs"]),
    }
    for label, good in checks.items():
        print(f"{'ok' if good else 'FAIL'}: {label}")
    return 0 if all(checks.values()) else 1


def main():
    if sys.argv[1:] == ["selftest"]:
        return selftest()
    if len(sys.argv) != 2:
        print("usage: prune.py <protected-pins.txt> <assets | selftest", file=sys.stderr)
        return 2
    try:
        with open(sys.argv[1]) as f:
            out = doomed(pins_of(f.read()), sys.stdin.read())
    except (OSError, ValueError) as e:
        print(f"::error::nothing is pruned: {e}", file=sys.stderr)
        return 1
    for asset, name in out:
        print(f"{asset}\t{name}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
