#!/usr/bin/env python3
# gw2 (jdrly/gw2-on-mac#690): two rules about the workflow files (docs/gw2/adr/0028).
#
#   workflows.py            checks both; exits 1 when one is broken
#   workflows.py --record   writes gw2.yml.diff anew, for a change that belongs in one file only
#
# 1. Nothing that costs money starts by itself. A workflow with any other trigger than
#    workflow_dispatch has to be under .github/ with every job on a runner in FREE, which
#    GitHub gives public repositories for nothing.
# 2. The two gw2.yml are the same but for the lines in gw2.yml.diff, which has what differs without
#    line numbers. So an edit made in both files needs nothing more, and one made in only one fails.
import glob
import subprocess
import sys

import yaml

DEPOT, GITHUB = ".depot/workflows/gw2.yml", ".github/workflows/gw2.yml"
RECORD = ".github/gw2/gw2.yml.diff"
FREE = {"ubuntu-latest", "ubuntu-24.04-arm"}


def unpaid(path, text):
    """what is wrong with a workflow's triggers, or None"""
    flow = yaml.safe_load(text)
    # YAML 1.1 reads the key "on" as true
    on = flow.get("on", flow.get(True))
    triggers = {on} if isinstance(on, str) else set(on)
    if triggers == {"workflow_dispatch"}:
        return None
    runners = {str(job.get("runs-on")) for job in flow["jobs"].values()}
    if path.startswith(".github/") and runners and runners <= FREE:
        return None
    return f"{path} starts on {', '.join(sorted(triggers))} and its jobs run on {', '.join(sorted(runners))}"


def difference():
    out = subprocess.run(["diff", DEPOT, GITHUB], capture_output=True, text=True)
    if out.returncode > 1:
        sys.exit(out.stderr)
    return "".join(line for line in out.stdout.splitlines(True) if line[0] in "<>-")


def selftest():
    def flow(on, runner):
        return f"on: {on}\njobs: {{a: {{runs-on: ubuntu-latest}}, b: {{runs-on: {runner}}}}}\n"

    return (unpaid(DEPOT, flow("{workflow_dispatch: }", "depot-macos-27")) is None
            and unpaid(".github/a.yml", flow("{push: , pull_request: }", "ubuntu-latest")) is None
            and unpaid(".github/a.yml", flow("{push: , pull_request: }", "ubuntu-24.04-arm")) is None
            and all(unpaid(p, flow(on, runner)) for p, on, runner in (
                (DEPOT, "push", "ubuntu-latest"),
                (DEPOT, "push", "ubuntu-24.04-arm"),
                (".github/a.yml", "push", "depot-ubuntu-24.04-arm-4"),
                (".github/a.yml", "push", "ubuntu-24.04-arm-16-cores"),
                (DEPOT, "{workflow_dispatch: , schedule: [{cron: 1 1 * * *}]}", "depot-macos-27"),
                (".github/a.yml", "[pull_request]", "xcode-27"))))


def main():
    if sys.argv[1:] == ["--record"]:
        with open(RECORD, "w") as f:
            f.write(difference())
        return 0
    if not selftest():
        sys.exit("::error::workflows.py's trigger check doesn't work")
    failed = 0
    for path in sorted(glob.glob(".depot/workflows/*") + glob.glob(".github/workflows/*")):
        with open(path) as f:
            wrong = unpaid(path, f.read())
        if wrong:
            print(f"::error::{wrong}: only free Linux jobs may start by themselves")
            failed = 1
    got = difference()
    if subprocess.run(["diff", RECORD, "-"], input=got, text=True).returncode:
        print(f"::error::{DEPOT} and {GITHUB} differ in other lines than {RECORD} has (above). Make the edit in both, "
              "or run .github/gw2/workflows.py --record when it belongs in one.")
        failed = 1
    if not failed:
        print("the workflows' triggers are free or by hand, and the two gw2.yml agree")
    return failed


if __name__ == "__main__":
    sys.exit(main())
