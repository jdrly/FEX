#!/usr/bin/env python3
# gw2: no path through the ARM64EC assembly in Source/Windows changes a callee-saved register without
# putting it back.
#
#   verify-arm64-asm.py <zig>
#   verify-arm64-asm.py --self-test <zig>
#
# zig's clang expands the macros. Then I follow every path from each label to where it leaves the file:
# a ret, a br, or a branch to a label that isn't in it. There x18-x30 and v6-v15 have to be what they
# were, as x18 is the TEB and x64 code expects all 128 bits of xmm6-xmm15 back. A register is put back
# only by loading all of it from the stack slot it was stored to. sp's own value isn't checked, nor is a
# register kept in another one: that is an error here until EXEMPT has it.
import pathlib
import re
import subprocess
import sys
import tempfile

SAVED = {f"x{n}" for n in range(18, 31)} | {f"v{n}" for n in range(6, 16)}
SIZE = {"w": 4, "x": 8, "b": 1, "h": 2, "s": 4, "d": 8, "q": 16}

# What a call may change: AAPCS64 has a callee keep only the lower half of v8-v15
CALL = {"x30"} | {f"v{n}" for n in range(6, 16)}

# What the code under a label, or a call there, changes on purpose. The sources have the reasons.
EXEMPT = {
    "Module.S": {
        # an exit from the JIT, which keeps nothing in x23, takes the x64 return address into lr
        "ExitFunctionSuspendResumePoint": {"x23", "x30"},
        "ret_sp_misaligned": {"x30"},
        # never returns to a caller
        "a call in BeginSimulation": CALL,
        # C++ calls these, and Wine's dispatcher returns with the lr it gets in x9
        "a call in #NtContinueNative": CALL,
        "a call in #NtRaiseExceptionNative": CALL,
        "a call in #NtAllocateVirtualMemoryExNative": CALL,
        "a call in #NtProtectVirtualMemoryNative": CALL,
        "a call in #NtQueryVirtualMemoryNative": CALL,
    },
    # C++ calls this too
    "LoadConfig.S": {"a call in __icall_helper_arm64ec": CALL - {"x30"}},
}

NO_RESULT = re.compile(r"(b|b\..*|br|ret|brk|[ct]bn?z|cmp|cmn|tst|ccmp|ccmn|fcmpe?|fccmpe?|msr|nop|hint|bti|svc|prfu?m|dmb|dsb|isb|"
                       r"ic|dc|clrex|yield|st(?!l?x[rp]).*)$")
SECOND_RESULT = re.compile(r"(ld(add|clr|eor|set|smax|smin|umax|umin)|swp)")
TWO_RESULTS = re.compile(r"(ldn?p|ldpsw|lda?xp|casp)")
STORE = re.compile(r"(stp|str|stur|stlr|stnp)([bh]?)$")
LOAD = re.compile(r"(ldp|ldr|ldur|ldnp)$")


def expand(zig, path):
    source = subprocess.run([zig, "clang", "-E", "-x", "assembler-with-cpp", "--target=arm64ec-windows-gnu", path],
                            check=True, capture_output=True).stdout
    run = subprocess.run([zig, "clang", "-cc1as", "-triple", "arm64ec-unknown-windows-gnu", "-filetype", "asm", "-o", "-"],
                         input=source, capture_output=True)
    if run.returncode:
        sys.exit(f"{path} doesn't assemble:\n{run.stderr.decode()}")
    return run.stdout.decode()


def parse(text):
    """The instructions as (label it is under, mnemonic, operands), and each label's index into them"""
    code, labels, named = [], {}, ""
    for line in text.splitlines():
        line = line.split("//")[0].strip()
        if m := re.fullmatch(r'"?([^"\s]+?)"?:', line):
            labels[m[1]] = len(code)
            if not m[1].startswith(".L"):
                named = m[1]
        elif re.match(r"[a-z]", line):
            mnemonic, _, rest = line.partition("\t")
            operands = re.findall(r"(?:\[[^]]*\]!?|\{[^}]*\}(?:\[\d+\])?|[^,\s][^,]*)", rest)
            code.append((named, mnemonic, [o.strip() for o in operands]))
    return code, labels


def register(operand):
    """x19 for w19 and x19, v8 for each of v8's names, or None"""
    if m := re.match(r"([wxbhsdqvz])(\d+)\b", operand):
        return ("x" if m[1] in "wx" else "v") + m[2]
    return None


def memory(operands):
    """The base register, the offset (None if it isn't a number), and pre, post or None for its writeback"""
    for i, operand in enumerate(operands):
        if m := re.fullmatch(r"\[(\w+)(?:,\s*([^]]*))?\](!?)", operand):
            after = operands[i + 1] if i + 1 < len(operands) else None
            offset = after or m[2] or "#0"
            number = int(offset[1:], 0) if re.fullmatch(r"#-?\w+", offset) else None
            return m[1], number, "post" if after else "pre" if m[3] else None
    return None, None, None


def results(mnemonic, operands):
    if mnemonic in ("bl", "blr"):
        return sorted(CALL)
    found = []
    if NO_RESULT.match(mnemonic) or not operands:
        pass
    elif operands[0].startswith("{"):
        numbers = [int(n) for n in re.findall(r"[vz](\d+)", operands[0])]
        if "-" in operands[0]:
            numbers = [n % 32 for n in range(numbers[0], numbers[1] + (32 if numbers[1] < numbers[0] else 0) + 1)]
        found = [f"v{n}" for n in numbers]
    elif SECOND_RESULT.match(mnemonic):
        found = [register(operands[1])]
    else:
        found = [register(o) for o in operands[:2 if TWO_RESULTS.match(mnemonic) else 1]]
    base, _, writeback = memory(operands)
    return found + ([register(base)] if writeback else [])


def step(index, instruction, state):
    """The state after an instruction: which registers are changed and by which instruction, which stack
    slots hold a caller's register, and where sp is, as (the instruction that set it, bytes from there)"""
    _, mnemonic, operands = instruction
    changed, slots, sp = state
    slots = dict(slots)
    base, offset, writeback = memory(operands)
    at = None
    if base == "sp":
        if sp and offset is not None:
            at = (sp[0], sp[1] + (0 if writeback == "post" else offset))
        if writeback:
            sp = (sp[0], sp[1] + offset) if sp and offset is not None else (index, 0)
    store = STORE.match(mnemonic)
    if base == "sp" and not (at if store else re.match(r"ld[nu]?[rp]", mnemonic)):
        slots = {}
    if store:
        values = operands[:2] if store[1] in ("stp", "stnp") else operands[:1]
        for i, value in enumerate(values if at else []):
            size = {"b": 1, "h": 2}.get(store[2]) or SIZE[value[0]]
            start = at[1] + i * size
            slots = {k: v for k, v in slots.items() if k[0] != at[0] or k[1] + SIZE[v[0]] <= start or k[1] >= start + size}
            name = register(value)
            if name in SAVED and value[0] in "xq" and name not in dict(changed):
                slots[at[0], start] = value
    if operands and operands[0] == "sp" and not NO_RESULT.match(mnemonic):
        by = re.fullmatch(r"#(\w+)", operands[2]) if len(operands) == 3 and operands[1] == "sp" else None
        sign = {"add": 1, "sub": -1}.get(mnemonic)
        sp = (sp[0], sp[1] + sign * int(by[1], 0)) if sp and by and sign else (index, 0)
    for i, name in enumerate(results(mnemonic, operands)):
        if name not in SAVED:
            continue
        changed = frozenset(c for c in changed if c[0] != name)
        value = operands[i] if i < len(operands) else ""
        if not (at and LOAD.match(mnemonic) and value[0] in "xq" and slots.get((at[0], at[1] + i * SIZE[value[0]])) == value):
            changed |= {(name, index)}
    # What is below sp belongs to whatever is called or interrupts next
    return changed, frozenset(s for s in slots.items() if sp and s[0][0] == sp[0] and s[0][1] >= sp[1]), sp


def merge(a, b):
    return a[0] | b[0], a[1] & b[1], a[2] if a[2] == b[2] else None


def check(text, exempt=None):
    exempt = exempt or {}
    code, labels = parse(text)
    exported = set(re.findall(r'^\s*\.globl\s+"?([^"\s]+)', text, re.M))
    found, reached, used = {}, set(), set()

    def show(index):
        return f"{code[index][1]} {', '.join(code[index][2])}".strip()

    def follow(entry):
        states = {labels[entry]: (frozenset(), frozenset(), (-1, 0))}
        work = [labels[entry]]
        while work:
            index = work.pop()
            if index >= len(code):
                continue
            reached.add(index)
            _, mnemonic, operands = code[index]
            after = step(index, code[index], states[index])
            follows, leaves = [index + 1], False
            if mnemonic in ("br", "ret", "brk"):
                follows, leaves = [], mnemonic != "brk"
            elif mnemonic == "b" or mnemonic.startswith("b.") or re.match(r"[ct]bn?z$", mnemonic):
                target = labels.get(operands[-1].strip('"'))
                follows = ([] if mnemonic == "b" else follows) + ([] if target is None else [target])
                leaves = target is None
            for name, by in after[0] if leaves else ():
                label = ("a call in " if code[by][1] in ("bl", "blr") else "") + code[by][0]
                if name in exempt.get(label, ()):
                    used.add((label, name))
                else:
                    found.setdefault((name, by), f"{entry}: `{show(by)}` under {code[by][0]} "
                                     f"changes {name}, which isn't put back at `{show(index)}`")
            for target in follows:
                state = merge(states[target], after) if target in states else after
                if states.get(target) != state:
                    states[target] = state
                    work.append(target)

    for label in labels:
        if label in exported:
            follow(label)
    for label, index in labels.items():
        if index < len(code) and index not in reached:
            follow(label)
    unused = {(label, name) for label, names in exempt.items() for name in names} - used
    return list(found.values()) + [f"EXEMPT has {name} under {label}, which nothing needs" for label, name in sorted(unused)], len(code)


# (what it shows, code, the register it has to name or None)
CASES = [
    ("an untouched leaf", "ldr w8, [x18, #0x48]\n fmov d16, x8\n str d9, [x0]\n cmp x19, x20\n ret", None),
    ("a changed GPR", "mov x19, x0\n ret", "x19"),
    ("half of a GPR", "mov w20, wzr\n ret", "x20"),
    ("the TEB", "mov x18, xzr\n ret", "x18"),
    ("the frame pointer", "mov x29, sp\n ret", "x29"),
    ("lr after a call", "bl other\n ret", "x30"),
    ("a changed vector register", "fadd v8.4s, v0.4s, v1.4s\n ret", "v8"),
    ("a scalar in one", "fmov s15, wzr\n ret", "v15"),
    ("one lane", "mov v9.s[1], w0\n ret", "v9"),
    ("the second of a pair", "ldp x0, x21, [x1]\n ret", "x21"),
    ("a list", "ld1 {v7.16b - v8.16b}, [x0]\n ret", "v8"),
    ("an atomic's result", ".arch_extension lse\n ldaddal x0, x22, [x1]\n ret", "x22"),
    ("a compare and swap's", ".arch_extension lse\n casal x23, x0, [x1]\n ret", "x23"),
    ("a status", "stxr w24, x0, [x1]\n ret", "x24"),
    ("a base's writeback", "str x0, [x25], #8\n ret", "x25"),
    ("a macro's register", ".macro M n\n mov x\\n, x0\n .endm\n .irp r, 9, 26\n M \\r\n .endr\n ret", "x26"),
    ("a branch out of the file", "mov x27, x0\n b other", "x27"),
    ("a conditional one", "mov x27, x0\n cbz x0, other\n mov x27, x1\n brk #0", "x27"),
    ("an indirect jump", "mov x28, x0\n br x1", "x28"),
    ("a save and restore", "stp x19, x30, [sp, #-32]!\n str q8, [sp, #16]\n mov x19, x0\n movi v8.4s, #0\n"
     " ldr q8, [sp, #16]\n ldp x19, x30, [sp], #32\n ret", None),
    ("one around a call", "stp x29, x30, [sp, #-176]!\n stp q6, q7, [sp, #16]\n stp q8, q9, [sp, #48]\n stp q10, q11, [sp, #80]\n"
     " stp q12, q13, [sp, #112]\n stp q14, q15, [sp, #144]\n bl other\n ldp q6, q7, [sp, #16]\n ldp q8, q9, [sp, #48]\n"
     " ldp q10, q11, [sp, #80]\n ldp q12, q13, [sp, #112]\n ldp q14, q15, [sp, #144]\n ldp x29, x30, [sp], #176\n ret", None),
    ("a vector register across a call", "bl other\n ret", "v6"),
    ("the upper half of one across an indirect call", "blr x16\n ret", "v15"),
    ("a save below sp", "stp x29, x30, [sp, #-16]\n blr x16\n ldp x29, x30, [sp, #-16]\n ret", "x30"),
    ("a restore from below sp", "str x19, [sp, #-16]!\n mov x19, x0\n add sp, sp, #16\n bl other\n ldr x19, [sp, #-16]\n ret", "x19"),
    ("another sp", "str x19, [sp, #-16]!\n mov x19, x0\n orr sp, x0, #0x10\n ldr x19, [sp], #16\n ret", "x19"),
    ("a restore after xzr", "stp x20, x19, [sp, #-16]!\n mov x19, x0\n ldp xzr, x19, [sp], #16\n ret", None),
    ("one with sub and add", "sub sp, sp, #32\n stp x19, x20, [sp, #16]\n mov x19, x0\n mov x20, x0\n"
     " ldp x19, x20, [sp, #16]\n add sp, sp, #32\n ret", None),
    ("a save without a restore", "str x19, [sp, #-16]!\n mov x19, x0\n add sp, sp, #16\n ret", "x19"),
    ("a restore without a save", "sub sp, sp, #16\n mov x19, x0\n ldr x19, [sp], #16\n ret", "x19"),
    ("a save that comes too late", "mov x19, x0\n str x19, [sp, #-16]!\n ldr x19, [sp], #16\n ret", "x19"),
    ("a restore from another slot", "stp x19, x20, [sp, #-16]!\n mov x19, x0\n ldp x20, x19, [sp], #16\n ret", "x19"),
    ("a slot that is written again", "str x19, [sp, #-16]!\n mov x19, x0\n str w0, [sp, #4]\n ldr x19, [sp], #16\n ret", "x19"),
    ("half of a vector register", "str d8, [sp, #-16]!\n movi v8.4s, #0\n ldr d8, [sp], #16\n ret", "v8"),
    ("one path that skips the restore", "str x19, [sp, #-16]!\n mov x19, x0\n cbz x0, 1f\n ldr x19, [sp], #16\n ret\n"
     "1:\n add sp, sp, #16\n ret", "x19"),
    ("a change after the restore", "str x19, [sp, #-16]!\n ldr x19, [sp], #16\n mov x19, x0\n ret", "x19"),
    ("a loop", "str x19, [sp, #-16]!\n1:\n add x19, x19, #1\n cmp x19, x0\n b.lo 1b\n ldr x19, [sp], #16\n ret", None),
    ("a function that nothing exports", "ret\nhidden:\n mov x19, x0\n ret", "x19"),
]


def selftest(zig):
    failures = 0
    with tempfile.TemporaryDirectory() as tmp:
        for name, body, register_ in CASES:
            path = pathlib.Path(tmp, "case.S")
            path.write_text(f".text\n.globl leaf\nleaf:\n {body}\n")
            problems, _ = check(expand(zig, path))
            if any(f"changes {register_}," in p for p in problems) if register_ else not problems:
                continue
            failures += 1
            print(f"::error::self-test, {name}: wanted {register_ or 'nothing'}, got {problems or 'nothing'}")
        path.write_text(".text\n.globl leaf\nleaf:\n mov x19, x0\n ret\n")
        text = expand(zig, path)
        if check(text, {"leaf": {"x19"}})[0] or not check(text, {"leaf": {"x19", "x20"}})[0]:
            failures += 1
            print("::error::self-test: an exemption has to cover its register, and be needed")
    print(f"{len(CASES) + 1 - failures} of {len(CASES) + 1} self-tests ok")
    return failures


def main():
    if sys.argv[1:2] == ["--self-test"]:
        return bool(selftest(sys.argv[2]))
    root = pathlib.Path(__file__).resolve().parents[2]
    failed = False
    for path in sorted(root.glob("Source/Windows/**/*.S")):
        problems, count = check(expand(sys.argv[1], path), EXEMPT.get(path.name))
        for problem in problems:
            print(f"::error file={path.relative_to(root)}::{problem}")
        failed |= bool(problems) or not count
        print(f"{path.relative_to(root)}: {count} instructions, {len(problems)} problems")
    return failed


if __name__ == "__main__":
    sys.exit(main())
