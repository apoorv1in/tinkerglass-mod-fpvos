#!/usr/bin/env python3
"""Runs the PC tests in parallel and skips the ones nothing has changed for.

    python3 tools/test.py [--all] [name ...]       (Linux or WSL, from anywhere)

The tests are the ones of .github/workflows/ci.yml, "Run host C unit tests". A test is run again when its commands, a
file its compiler reads, contract.json or mod.json differ from when it last passed. --all runs every one: do that before
a commit. A name runs only the tests whose program has it.

SPDX-License-Identifier: AGPL-3.0-or-later
"""
import concurrent.futures
import hashlib
import os
import re
import shlex
import subprocess
import sys
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = "/tmp/fpvos-test-" + hashlib.sha256(ROOT.encode()).hexdigest()[:8]
SDK = os.environ.get("TINKERGLASS") or next(
    (p for p in (os.path.join(ROOT, "tinkerglass"), os.path.join(ROOT, "..", "tinkerglass-n3"),
                 os.path.join(ROOT, "..", "tinkerglass")) if os.path.isdir(os.path.join(p, "device", "sdk"))),
    os.path.join(ROOT, "tinkerglass"))


def jobs():
    """[(name, preamble + commands)] out of the CI step."""
    with open(os.path.join(ROOT, ".github/workflows/ci.yml"), encoding="utf-8") as f:
        text = f.read()
    step = text.split("- name: Run host C unit tests", 1)[1].split("run: |\n", 1)[1]
    lines = []
    for line in step.splitlines():
        if line.strip() and not line.startswith("          "):
            break
        lines.append(line[10:])
    step = "\n".join(lines).replace("\\\n", " ")
    step = step.replace("-Itinkerglass/device/sdk", "-I" + shlex.quote(os.path.join(SDK, "device", "sdk")))
    step = step.replace("/tmp/", OUT + "/")
    preamble, found = [], []
    for line in filter(str.strip, step.splitlines()):
        if re.match(r"[A-Z_]+=", line):
            preamble.append(line)
        elif line.startswith("cc "):
            found.append((os.path.basename(line.split(" -o ", 1)[1].split()[0]), [line]))
        else:
            found[-1][1].append(line)
    return [(name, preamble, commands) for name, commands in found]


def fingerprint(preamble, commands):
    """A hash of all the job is made of, or None if the compiler cannot say what it reads."""
    build = re.sub(r" -o \S+| -l\S+| -rdynamic", "", commands[0]) + " -MM"
    dep = subprocess.run(["bash", "-ec", "\n".join(preamble + [build])], cwd=ROOT, capture_output=True, text=True)
    if dep.returncode:
        return None
    files = {w for w in dep.stdout.replace("\\\n", " ").split() if not w.endswith(":")}
    h = hashlib.sha256("\n".join(preamble + commands).encode())
    for path in sorted(files | {"contract.json", "mod.json"}):
        with open(os.path.join(ROOT, path), "rb") as f:
            h.update(path.encode() + b"\0" + f.read())
    return h.hexdigest()


def run(job, everything):
    name, preamble, commands = job
    start = time.monotonic()
    stamp = os.path.join(OUT, name + ".passed")
    now = fingerprint(preamble, commands)
    if not everything and now and os.path.exists(stamp):
        with open(stamp) as f:
            if f.read() == now:
                return name, "unchanged", 0.0, ""
    if os.path.exists(stamp):
        os.remove(stamp)
    done = subprocess.run(["bash", "-ec", "\n".join(preamble + commands)], cwd=ROOT, capture_output=True, text=True,
                          errors="replace")
    if done.returncode == 0 and now:
        with open(stamp, "w") as f:
            f.write(now)
    state = "ok" if done.returncode == 0 else "FAIL"
    return name, state, time.monotonic() - start, done.stdout + done.stderr


def main():
    args = sys.argv[1:]
    everything = "--all" in args
    names = [a for a in args if not a.startswith("--")]
    todo = [j for j in jobs() if not names or any(n in j[0] for n in names)]
    os.makedirs(OUT, exist_ok=True)
    start, failed, skipped = time.monotonic(), 0, 0
    with concurrent.futures.ThreadPoolExecutor(os.cpu_count()) as pool:
        for done in concurrent.futures.as_completed([pool.submit(run, j, everything) for j in todo]):
            name, state, seconds, output = done.result()
            if state == "unchanged":
                skipped += 1
                continue
            print(f"{state:4} {seconds:6.1f}s  {name}", flush=True)
            if state == "FAIL":
                failed += 1
                print("\n".join(output.splitlines()[-30:]))
    print(f"{len(todo) - failed - skipped} passed, {failed} failed, {skipped} unchanged, "
          f"{time.monotonic() - start:.1f}s")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
