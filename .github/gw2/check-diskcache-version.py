#!/usr/bin/env python3
# gw2: a branch that changes what the disk cache stores raises its FormatVersion, as a new FEX would
# otherwise read an old blob or block tail by the new layout.
#
#   check-diskcache-version.py [--self-test]
#
# Compares the checkout with where it left origin/gw2-on-mac, in the pieces of source that PIECES names:
# the structs that are stored and the code that writes what follows them. Comments and whitespace don't
# count. Code there that stores nothing belongs outside of the piece, or it needs a bump too. Whether
# other code generation changed isn't checked here: AGENTS.md has that rule.
import pathlib
import re
import subprocess
import sys

CORE = "FEXCore/Source/Interface/Core/"
VERSION_FILE = CORE + "DiskCache.h"
VERSION = r"constexpr uint16_t FormatVersion = (\d+);"

# file: (where a piece starts, where it ends or None for its closing brace). No start is the whole file.
PIECES = {
    CORE + "CPUBackend.h": [
        (r"struct JITCodeHeader \{", None),
        (r"struct JITCodeTail \{", None),
        (r"enum PendingVectorHeader : ", None),
        (r"enum X87StackMapFormat : ", None),
        (r"enum X87StackMapHeader : ", None),
        (r"enum X87StackMapLocation : ", None),
    ],
    CORE + "JIT/JIT.cpp": [(r"JITCodeTail JITBlockTail \{", r"SetCursorOffset\(JITRIPEntriesLocation ")],
    CORE + "JIT/MiscOps.cpp": [(r"DEF_OP\(X87StackMap\) \{", None), (r"DEF_OP\(PendingVector\) \{", None)],
    CORE + "JIT/Relocations.h": [(r"enum class RelocationTypes : ", None), (r"enum class NamedSymbol : ", None)],
    "FEXCore/include/FEXCore/IR/IR.h": [(r"enum class PendingVectorState : ", None)],
    "FEXCore/Source/Utils/variable_length_integer.h": [(None, None)],
    VERSION_FILE: [
        (r"\bfoz_payload_key \{", None),
        (r"\bfoz_payload_header \{", None),
        (r"\bBlobFixedHeader \{", None),
        (r"\bBlobSmallRelocation \{", None),
        (r"\bBlobThunkRelocation \{", None),
    ],
    CORE + "DiskCache.cpp": [
        (r"struct __attribute__\(\(packed\)\) mesa_index_db_file_entry \{", None),
        (r"\bIndexExtraBlobHeader \{", None),
        (r"MesaFOZ::foz_payload_key Key = \{\};", r"bool StoreDisk = true;"),
        (r"const size_t HeaderOffset = 0;", r"fextl::vector<uint32_t> ExactGuestCodeExtents;"),
    ],
}


def find(text, start, end):
    """The piece without comments and whitespace, or None if it isn't there exactly once"""
    text = re.sub(r"//[^\n]*|/\*.*?\*/", "", text, flags=re.S)
    if start:
        starts = list(re.finditer(start, text))
        if len(starts) != 1:
            return None
        text = text[starts[0].start():]
        if end:
            stop = re.search(end, text)
            if not stop:
                return None
            text = text[:stop.start()]
        else:
            depth = 0
            for brace in re.finditer(r"[{}]", text):
                depth += 1 if brace[0] == "{" else -1
                if not depth:
                    text = text[:brace.end()]
                    break
    return "".join(text.split())


def title(path, start):
    """A piece's name in messages"""
    return path + ": " + (start or "the file").replace("\\b", "").replace("\\", "")


def problems(base, head):
    """What is wrong between two trees, each a dict of the files in PIECES"""
    changed, lost = [], []
    for path, pieces in PIECES.items():
        for start, end in pieces:
            new = find(head[path], start, end)
            name = title(path, start)
            if new is None:
                lost.append(f"{name} isn't there once. PIECES in check-diskcache-version.py has to follow")
            elif new != find(base[path], start, end):
                changed.append(name)
    was, now = (int(re.search(VERSION, tree[VERSION_FILE])[1]) for tree in (base, head))
    if now < was:
        lost.append(f"FormatVersion goes back from {was} to {now}")
    elif changed and now == was:
        lost += [f"FormatVersion is still {was}, but the disk cache's layout changed in {name}" for name in changed]
    return lost, changed, was, now


def selftest(tree):
    def edit(path, old, new, bump=0):
        assert tree[path].count(old) == 1, f"{path}: {old}"
        out = {**tree, path: tree[path].replace(old, new)}
        out[VERSION_FILE] = re.sub(VERSION, lambda m: m[0].replace(m[1], str(int(m[1]) + bump)), out[VERSION_FILE])
        return bool(problems(tree, out)[0])

    tail = (CORE + "CPUBackend.h", "bool HasPendingVectors;")
    writer = (CORE + "JIT/JIT.cpp", "Encode(JITRIPEntriesLocation, SuspendSafePoints.size())")
    checks = {
        "no change passes": not problems(tree, tree)[0],
        "a new field in the tail without a bump fails": edit(*tail, "bool HasPendingVectors; bool More;"),
        "and with one passes": not edit(*tail, "bool HasPendingVectors; bool More;", 1),
        "and with a version that goes back fails": edit(*tail, "bool HasPendingVectors; bool More;", -1),
        "a comment and new line breaks pass": not edit(*tail, "bool\n  HasPendingVectors; // more"),
        "another count after the tail without a bump fails": edit(*writer, "Encode(JITRIPEntriesLocation, 2 * SuspendSafePoints.size())"),
        "a piece that was renamed fails, bumped or not": edit(CORE + "CPUBackend.h", "struct JITCodeTail {", "struct Tail {", 1),
        "a change outside the pieces passes": not edit(CORE + "CPUBackend.h", "virtual void ClearCache() {}", ""),
    }
    for path, pieces in PIECES.items():
        for start, end in pieces:
            at = re.search(start, tree[path]).end() if start else len(tree[path])
            out = {**tree, path: tree[path][:at] + (" int More; {" if start and start.endswith(": ") else " int More; ") + tree[path][at:]}
            checks[f"{title(path, start)} is compared"] = bool(problems(tree, out)[0])
    for label, good in checks.items():
        print(f"{'ok' if good else 'FAIL'}: {label}")
    return 0 if all(checks.values()) else 1


def main():
    root = pathlib.Path(__file__).resolve().parents[2]
    head = {path: (root / path).read_text() for path in PIECES}
    if sys.argv[1:] == ["--self-test"]:
        return selftest(head)

    def git(*args):
        return subprocess.run(["git", "-C", root, *args], check=True, stdout=subprocess.PIPE, text=True).stdout

    since = git("merge-base", "origin/gw2-on-mac", "HEAD").strip()
    wrong, changed, was, now = problems({path: git("show", f"{since}:{path}") for path in PIECES}, head)
    for line in wrong:
        print(f"::error::{line}")
    if not wrong:
        print(f"the disk cache's layout {'changed' if changed else 'is the same'} since {since[:11]}, FormatVersion {was} -> {now}")
    return bool(wrong)


if __name__ == "__main__":
    sys.exit(main())
