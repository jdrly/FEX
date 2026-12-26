#!/usr/bin/env python3
# gw2 (jdrly/gw2-on-mac#572): the saved build of the engine's commit, which a work branch may use
# in place of a build of its own. docs/gw2/adr/0027 has the rules. It runs nothing it reads.
#
#   cache.py identity <file> <name>=<value>... -- <path>...
#   cache.py seal <dir> <identity file>
#   cache.py check <dir> <identity file>
#   cache.py selftest
#
# identity: writes what an entry is built from and with into <file>, a line for each <name>, none
#   of which may be empty, and one with the sha256 of each <path>. Prints the sha256 of it all,
#   which is the cache's key.
# seal: writes <dir>/identity.txt, a copy of <identity file>, and <dir>/manifest.json, the sha256
#   of every file in <dir>. <dir> has to hold what fex.zsh build, compare.py record and compare.py
#   baseline leave: files/, record/record.json and baseline.md.
# check: exits 1 unless <dir> has all of that, its identity is <identity file>'s byte for byte, and
#   its files are exactly the manifest's. Whether those files are the engine's is compare.py
#   baseline's to say, and the workflow asks it every time.
import hashlib
import json
import os
import shutil
import sys
import tempfile

SEAL = ("identity.txt", "manifest.json")
NEEDS = ("files/aarch64-windows/libarm64ecfex.dll", "files/aarch64-windows/libwow64fex.dll",
         "files/aarch64-unix/libarm64ecfex.so", "files/aarch64-unix/libwow64fex.so",
         "record/record.json", "baseline.md")


class Bad(Exception):
    pass


def sha256(path):
    with open(path, "rb") as f:
        return hashlib.sha256(f.read()).hexdigest()


def identity(out, args):
    if "--" not in args:
        raise Bad("no -- before the paths")
    values, paths = args[:args.index("--")], args[args.index("--") + 1:]
    lines, names = [], set()
    for v in values:
        name, eq, value = v.partition("=")
        if not (name and eq and value.strip()) or "\n" in v or name in names:
            raise Bad(f"{name or v}: every line of the identity needs a name of its own and a value")
        names.add(name)
        lines.append(f"{name}: {value.strip()}")
    if not values or not paths:
        raise Bad("an identity needs values and paths")
    lines += [f"{os.path.basename(p)}: sha256 {sha256(p)}" for p in paths]
    with open(out, "w") as f:
        f.write("\n".join(lines) + "\n")
    print(sha256(out))


def manifest(directory):
    """the sha256 of every file but the seal. A symlink could lead anywhere, and no build makes one."""
    out = {}
    for d, dirs, files in os.walk(directory):
        for n in dirs + files:
            path = os.path.join(d, n)
            rel = os.path.relpath(path, directory)
            if os.path.islink(path) or not (os.path.isdir(path) or os.path.isfile(path)):
                raise Bad(f"{rel} is neither a file nor a directory")
            if n in files and rel not in SEAL:
                out[rel] = sha256(path)
    missing = [n for n in NEEDS if n not in out]
    if missing:
        raise Bad(f"no {', '.join(missing)}")
    return out


def seal(directory, ident):
    files = manifest(directory)
    shutil.copyfile(ident, os.path.join(directory, "identity.txt"))
    with open(os.path.join(directory, "manifest.json"), "w") as f:
        json.dump(files, f, indent=1, sort_keys=True)
    print(f"sealed {len(files)} files, {sum(os.path.getsize(os.path.join(directory, n)) for n in files) / 1e6:.0f} MB")


def check(directory, ident):
    with open(ident, "rb") as f:
        mine = f.read()
    with open(os.path.join(directory, "identity.txt"), "rb") as f:
        theirs = f.read()
    if not mine.strip() or mine != theirs:
        raise Bad("it was built from or with something else")
    with open(os.path.join(directory, "manifest.json")) as f:
        want = json.load(f)
    if not isinstance(want, dict):
        raise Bad("manifest.json isn't a JSON object")
    have = manifest(directory)
    if have != want:
        bad = sorted(n for n in set(have) | set(want) if have.get(n) != want.get(n))
        raise Bad(f"{len(bad)} files aren't what was saved: {', '.join(map(str, bad[:5]))}")
    print(f"the saved build of the engine's commit is whole, {len(have)} files, and its identity is this run's")


# selftest

def selftest():
    import contextlib
    import io
    status = []

    def run(*a):
        """(exit, what it printed)"""
        out = io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(out):
            code = main(list(a))
        return code, out.getvalue()

    def expect(label, got, code, needle=""):
        good = got[0] == code and needle in got[1]
        status.append(good)
        print(f"{'ok' if good else 'FAIL'}: {label}: exit {got[0]}, {got[1].strip()}")

    with tempfile.TemporaryDirectory() as t:
        def put(path, data):
            path = os.path.join(t, path)
            os.makedirs(os.path.dirname(path), exist_ok=True)
            with open(path, "w") as f:
                f.write(data)
            return path

        script, ident = put("fex.zsh", "one"), os.path.join(t, "id")
        first = run("identity", ident, "os=27 (26A434)", "gate=structural", "--", script)
        expect("an identity", first, 0, sha256(ident))
        with open(ident) as f:
            text = f.read()
        status.append(text == f"os: 27 (26A434)\ngate: structural\nfex.zsh: sha256 {sha256(script)}\n")
        print(f"{'ok' if status[-1] else 'FAIL'}: its lines")
        other = os.path.join(t, "id2")
        expect("the same again has the same key", run("identity", other, "os=27 (26A434)", "gate=structural", "--", script), 0, first[1])
        for label, args in (("another value", ("os=27 (26A435)", "gate=structural")), ("another gate", ("os=27 (26A434)", "gate=strict"))):
            got = run("identity", other, *args, "--", script)
            status.append(got[0] == 0 and got[1] != first[1])
            print(f"{'ok' if status[-1] else 'FAIL'}: {label} has another key")
        put("fex.zsh", "two")
        got = run("identity", other, "os=27 (26A434)", "gate=structural", "--", script)
        status.append(got[0] == 0 and got[1] != first[1])
        print(f"{'ok' if status[-1] else 'FAIL'}: another script has another key")
        for label, args in (("an empty value", ("os=", "--", script)), ("a blank value", ("os= ", "--", script)),
                            ("no value", ("os", "--", script)), ("a name twice", ("os=1", "os=2", "--", script)),
                            ("two lines", ("os=1\nxcode: 27", "--", script)), ("no paths", ("os=1", "--")),
                            ("no --", ("os=1", script)), ("a path that isn't there", ("os=1", "--", script + "x"))):
            expect(f"{label} is refused", run("identity", other, *args), 1)

        entry = os.path.join(t, "entry")
        expect("an empty entry isn't sealed", (os.mkdir(entry), run("seal", entry, ident))[1], 1, "no files/")
        for n in NEEDS:
            put(f"entry/{n}", n)
        put("entry/files/unstripped/a.dll", "object")
        expect("a sealed entry", run("seal", entry, ident), 0, "sealed 7 files")
        expect("passes", run("check", entry, ident), 0, "is whole, 7 files")
        expect("another identity is refused", run("check", entry, other), 1, "something else")
        expect("an empty identity is refused", run("check", entry, put("empty", "")), 1, "something else")
        expect("no entry is refused", run("check", os.path.join(t, "none"), ident), 1)

        def broken(label, needle, edit):
            copy = os.path.join(t, "copy")
            shutil.copytree(entry, copy)
            edit(copy)
            expect(f"{label} is refused", run("check", copy, ident), 1, needle)
            shutil.rmtree(copy)

        def reseal(d, value):
            put("copy/manifest.json", value)

        broken("a changed DLL", NEEDS[0], lambda d: put(f"copy/{NEEDS[0]}", "x"))
        broken("a changed file beside them", "a.dll", lambda d: put("copy/files/unstripped/a.dll", "x"))
        broken("a changed record", "record.json", lambda d: put("copy/record/record.json", "{}"))
        broken("an extra file", "extra", lambda d: put("copy/files/extra", ""))
        broken("a missing file beside them", "a.dll", lambda d: os.remove(os.path.join(d, "files/unstripped/a.dll")))
        broken("a missing baseline.md", "baseline.md", lambda d: os.remove(os.path.join(d, "baseline.md")))
        broken("a symlink", "neither", lambda d: os.symlink("/etc/hosts", os.path.join(d, "files/link")))
        broken("no manifest", "manifest.json", lambda d: os.remove(os.path.join(d, "manifest.json")))
        broken("no identity", "identity.txt", lambda d: os.remove(os.path.join(d, "identity.txt")))
        broken("a manifest that isn't JSON", "", lambda d: reseal(d, "{"))
        broken("a manifest that is a list", "isn't a JSON object", lambda d: reseal(d, "[]"))
        broken("a manifest that is a number", "isn't a JSON object", lambda d: reseal(d, "5"))
        broken("a manifest that leaves a file out", "a.dll",
               lambda d: reseal(d, json.dumps({n: sha256(os.path.join(d, n)) for n in NEEDS})))
    print(f"\nselftest: {sum(status)} of {len(status)} passed")
    return 0 if all(status) else 1


def main(a):
    if a == ["selftest"]:
        return selftest()
    try:
        if a[:1] == ["identity"] and len(a) > 2:
            identity(a[1], a[2:])
        elif a[:1] == ["seal"] and len(a) == 3:
            seal(a[1], a[2])
        elif a[:1] == ["check"] and len(a) == 3:
            check(a[1], a[2])
        else:
            print("usage: cache.py identity <file> <name>=<value>... -- <path>... | seal <dir> <identity file> | "
                  "check <dir> <identity file> | selftest", file=sys.stderr)
            return 2
    except (Bad, OSError, ValueError, TypeError) as e:
        print(f"cache.py {a[0]}: {e}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
