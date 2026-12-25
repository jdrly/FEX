#!/usr/bin/env python3
# gw2 (jdrly/gw2-on-mac#572): what a run of the GW2 workflow owes, from what a pull request
# changes. docs/gw2/adr/0027 has the reasons. It reads files and runs nothing.
#
#   scope.py pull-request <compare.json> <cases.zsh>
#   scope.py push <green>
#   scope.py schedule
#   scope.py selftest
#
# <compare.json> is GitHub's compare of the pull request's base with its head, <cases.zsh> the test
# stage's cases, whose FEX_* names are the switches I look for. <green> is 1 when a green pull
# request run that ran every engine case tested the pushed tree. Prints name=value lines for
# $GITHUB_OUTPUT, and why on stderr:
#
#   docs=1       only documents change (*.md, docs/): lint is all that runs
#   tests=full   every case of the engine test stage
#        =fast   the short list of tests/gw2/engine.zsh, GW2_SCOPE=fast
#        =smoke  a push whose tree a full pull request run tested: Mach9's smoke program
#   switches=…   the FEX_* names the diff touches. The fast stage runs every case that sets one
#   baseline=cache | fresh   whether a saved build of the engine's commit may stand in for a build
#   passes=all | none | cuts | inline …   the core job's assembly passes besides asm itself
#
# Any doubt is everything: a list or a patch I can't read whole, a submodule that moves, and a
# change to the tests, the scripts or the workflow all give tests=full, baseline=fresh, passes=all.
import json
import re
import sys

EVERYTHING = {"docs": "0", "tests": "full", "switches": "", "baseline": "fresh", "passes": "all"}
# GitHub's compare lists this many files at most
CAP = 300
# what decides what runs and how it is judged
MACHINERY = (".depot/", ".github/", "tests/gw2/")
CORE = ("FEXCore/Source/Interface/Core/", "FEXCore/Source/Interface/IR/")
# where FEX_INLINECALLS and its siblings live
INLINING = {"FEXCore/Source/Interface/Core/Frontend.cpp", "FEXCore/Source/Interface/Core/Frontend.h",
            "FEXCore/Source/Interface/Core/Core.cpp", "FEXCore/Source/Interface/Core/OpcodeDispatcher.cpp",
            "FEXCore/Source/Interface/Core/OpcodeDispatcher.h", "FEXCore/Source/Interface/Context/Context.h"}
# where all the options stand side by side, so only a changed line there touches a switch. In any
# other source the lines around a change count too: it may sit under an if on the switch.
OPTION_LISTS = {"FEXCore/Source/Interface/Config/Config.json.in", "FEXCore/Source/Interface/Context/Context.h"}
# FEX's own tests set switches, but none is implemented there, and each change to code generation
# rewrites the version in every listing under unittests/InstructionCountCI
TESTS = ("unittests/", "FEXCore/unittests/")
# the passes that only turn one switch off
OFF_PASSES = {"FEX_DISPATCHERL1LOOKUP": "l1lookup-off", "FEX_ENTRYHEADERLOOKUP": "lookup-off"}


class Unreadable(Exception):
    pass


def is_doc(path):
    return path.endswith(".md") or path.startswith("docs/")


def paths_of(f):
    """a changed file's path, and a renamed one's old path"""
    return [f["filename"]] + ([f["previous_filename"]] if f.get("previous_filename") else [])


def patch_of(f):
    """the file's whole patch, or Unreadable: GitHub leaves out or cuts a patch that is too long"""
    patch = f.get("patch")
    if patch is None:
        # a file that only moved. Code that becomes a document is gone, and nothing shows it.
        if f["status"] == "renamed" and f["changes"] == 0 and not any(map(is_doc, paths_of(f))):
            return ""
        raise Unreadable(f"no patch of {f['filename']}")
    lines = patch.split("\n")
    added, removed = (sum(1 for l in lines if l.startswith(c)) for c in "+-")
    if (added, removed) != (f["additions"], f["deletions"]):
        raise Unreadable(f"only a part of the patch of {f['filename']}")
    if any(re.match(r"[-+]Subproject commit ", l) for l in lines):
        raise Unreadable(f"{f['filename']} is a submodule, whose changes the patch doesn't show")
    return patch


def squash(text):
    """a switch is FEX_INLINECALLS_SMALL, InlineCalls_Small or INLINECALLSSMALL"""
    return text.lower().replace("_", "")


def pull_request(compare, cases):
    files = compare["files"]
    if not 0 < len(files) < CAP:
        raise Unreadable(f"{len(files)} files in GitHub's compare, which lists {CAP} at most")
    paths = [p for f in files for p in paths_of(f)]
    if all(map(is_doc, paths)):
        return dict(EVERYTHING, docs="1"), "only documents change"
    names = sorted(set(re.findall(r"\bFEX_[A-Z0-9_]*[A-Z0-9]\b", cases)))
    if not names:
        raise Unreadable("no FEX_* switch in the cases")
    for p in paths:
        if p.startswith(MACHINERY) and not is_doc(p):
            return dict(EVERYTHING), f"{p} changes"
    text = []
    for f in files:
        if not all(map(is_doc, paths_of(f))):
            lines = patch_of(f).split("\n")
            if f["filename"] in OPTION_LISTS:
                lines = [l for l in lines if l.startswith(("+", "-"))]
            if not f["filename"].startswith(TESTS):
                text += map(squash, lines)
    text = "\n".join(text)
    switches = [n for n in names if squash(n[len("FEX_"):]) in text]
    passes = {OFF_PASSES[s] for s in switches if s in OFF_PASSES}
    code = [p for p in paths if not is_doc(p)]
    if any(p.startswith(CORE) for p in code):
        passes.add("cuts")
    if any(p in INLINING for p in code) or any(s.startswith("FEX_INLINE") for s in switches):
        # asm-inline has to fail what asm-cuts fails, so it never runs alone
        passes |= {"cuts", "inline"}
    return {"docs": "0", "tests": "fast", "switches": " ".join(switches), "baseline": "cache",
            "passes": " ".join(sorted(passes)) or "none"}, f"{len(files)} files change, none of them the tests or the workflow"


def decide(args):
    """(outputs, why)"""
    if args[0] == "push":
        if args[1] == "1":
            return dict(EVERYTHING, tests="smoke"), "a push whose tree a full pull request run tested"
        return dict(EVERYTHING), "a push whose tree no full pull request run tested"
    if args[0] == "schedule":
        return dict(EVERYTHING), "the nightly run"
    try:
        with open(args[1]) as f:
            compare = json.load(f)
        with open(args[2]) as f:
            cases = f.read()
        return pull_request(compare, cases)
    except Unreadable as e:
        return dict(EVERYTHING), str(e)
    except (OSError, ValueError, KeyError, TypeError, AttributeError) as e:
        return dict(EVERYTHING), f"I can't read what this pull request changes ({type(e).__name__}: {e})"


# selftest

def selftest():
    import os
    import tempfile
    status = []
    cases = "check a mine FEX_COPYPROP=1 FEX_INLINECALLS=8 FEX_INLINECALLS_SMALL=2\n" \
            "check b mine FEX_DISPATCHERL1LOOKUP=0 FEX_ENTRYHEADERLOOKUP=0 FEX_TIGHT_CAS=1\n"

    def change(name, patch="@@ -1 +1 @@\n-a\n+b", **more):
        lines = (patch or "").split("\n")
        f = {"filename": name, "status": "modified", "additions": sum(l.startswith("+") for l in lines),
             "deletions": sum(l.startswith("-") for l in lines)}
        f["changes"] = f["additions"] + f["deletions"]
        if patch is not None:
            f["patch"] = patch
        return {**f, **more}

    with tempfile.TemporaryDirectory() as t:
        def put(name, text):
            path = os.path.join(t, name)
            with open(path, "w") as f:
                f.write(text)
            return path

        def expect(label, args, **want):
            got, why = decide(args)
            good = set(got) == set(EVERYTHING) and all(got[k] == v for k, v in want.items())
            status.append(good)
            print(f"{'ok' if good else 'FAIL'}: {label}: {got} ({why})")

        def pr(label, files, text=cases, **want):
            expect(label, ["pull-request", put("compare", json.dumps({"files": files})), put("cases", text)], **want)

        everything = EVERYTHING
        jit = "FEXCore/Source/Interface/Core/JIT/ALUOps.cpp"
        fast = dict(docs="0", tests="fast", baseline="cache")

        pr("documents only", [change("AGENTS.md"), change("docs/gw2/x.png", None), change("FEXCore/Readme.md")], docs="1")
        pr("a document renamed to code", [change("Source/a.cpp", previous_filename="docs/a.md")], **fast)
        pr("code renamed to a document", [change("docs/a.md", None, status="renamed", previous_filename="Source/a.cpp")],
           docs="0", tests="full")
        pr("a pure rename of code", [change("Source/b.cpp", None, status="renamed", previous_filename="Source/a.cpp")],
           **fast, passes="none")
        pr("code outside Core", [change("Source/Windows/ARM64EC/Module.cpp")], **fast, switches="", passes="none")
        pr("the JIT", [change(jit), change("docs/a.md")], **fast, switches="", passes="cuts")
        pr("an IR pass", [change("FEXCore/Source/Interface/IR/Passes/IRValidation.cpp")], **fast, passes="cuts")
        pr("a file the inliner is in", [change("FEXCore/Source/Interface/Core/Frontend.cpp")], **fast, passes="cuts inline")
        pr("a switch by its option's name", [change(jit, "@@ -1,2 +1,2 @@ void CopyProp()\n if (Config.CopyProp())\n-a\n+b")],
           **fast, switches="FEX_COPYPROP", passes="cuts")
        pr("a switch with an underscore, written without", [change(jit, "@@ -1 +1 @@\n-a\n+TightCAS")],
           **fast, switches="FEX_TIGHT_CAS")
        pr("an inlining switch elsewhere", [change("Source/a.cpp", "@@ -1 +1 @@\n-a\n+INLINECALLS_SMALL")], **fast,
           switches="FEX_INLINECALLS FEX_INLINECALLS_SMALL", passes="cuts inline")
        pr("the two lookups", [change("Source/a.cpp", "@@ -1 +1 @@\n-DispatcherL1Lookup\n+EntryHeaderLookup")], **fast,
           passes="l1lookup-off lookup-off")
        options = "FEXCore/Source/Interface/Config/Config.json.in"
        pr("a switch beside a new option", [change(options, "@@ -1,2 +1,3 @@\n CopyProp\n+NewOption")], **fast, switches="")
        pr("a switch whose default changes", [change(options, "@@ -1 +1 @@\n-CopyProp 0\n+CopyProp 1")], **fast,
           switches="FEX_COPYPROP")
        pr("switches a document or a listing names",
           [change(jit), change("docs/a.md", "@@ -1 +1 @@\n-a\n+FEX_COPYPROP"),
            change("unittests/InstructionCountCI/Primary.json", "@@ -1,2 +1,2 @@\n FEX_COPYPROP\n-78\n+79")], **fast, switches="")
        for p in ("tests/gw2/slots.c", ".github/gw2/fex.zsh", ".github/gw2/compare.py", ".github/workflows/gw2.yml",
                  ".depot/workflows/gw2.yml"):
            pr(f"{p}", [change(jit), change(p)], **everything)
        pr("a test renamed away", [change("Source/a.c", previous_filename="tests/gw2/a.c")], **everything)
        pr("a patch GitHub left out", [change(jit, None, additions=9000, changes=9000)], **everything)
        pr("a binary file", [change("Data/a.bin", None)], **everything)
        pr("a patch GitHub cut", [change(jit, additions=2)], **everything)
        pr("a submodule", [change("External/fmt", "@@ -1 +1 @@\n-Subproject commit 1\n+Subproject commit 2")], **everything)
        pr("a list at GitHub's cap", [change(f"docs/{i}.md") for i in range(CAP)], **everything)
        pr("a list one under it", [change(f"docs/{i}.md") for i in range(CAP - 1)], docs="1")
        pr("no files", [], **everything)
        pr("cases without a switch", [change(jit)], "check a mine\n", **everything)
        good = put("cases", cases)
        for label, text in (("an empty answer", ""), ("not JSON", "<html>"), ("an error message", '{"message": "Not Found"}'),
                            ("a list", "[]"), ("files that aren't a list", '{"files": 5}'), ("files without names", '{"files": [{}]}'),
                            ("null", "null")):
            expect(label, ["pull-request", put("bad", text), good], **everything)
        expect("no answer at all", ["pull-request", os.path.join(t, "none"), good], **everything)
        expect("no cases at all", ["pull-request", put("one", json.dumps({"files": [change(jit)]})), os.path.join(t, "none")],
               **everything)
        expect("a push nothing tested", ["push", "0"], **everything)
        expect("a push whose lookup said nothing", ["push", ""], **everything)
        expect("a push a full run tested", ["push", "1"], **dict(everything, tests="smoke"))
        expect("the nightly run", ["schedule"], **everything)
    print(f"\nselftest: {sum(status)} of {len(status)} passed")
    return 0 if all(status) else 1


def main():
    a = sys.argv[1:]
    if a == ["selftest"]:
        return selftest()
    if {"pull-request": 3, "push": 2, "schedule": 1}.get(a[0] if a else None) != len(a):
        print("usage: scope.py pull-request <compare.json> <cases.zsh> | push <green> | schedule | selftest", file=sys.stderr)
        return 2
    outputs, why = decide(a)
    for k, v in outputs.items():
        print(f"{k}={v}")
    print(why, file=sys.stderr)
    return 0


if __name__ == "__main__":
    sys.exit(main())
