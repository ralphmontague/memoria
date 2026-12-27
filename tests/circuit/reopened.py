#!/usr/bin/env python3
# Copyright 2026 Ralph Montague
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

"""A script's lines, each a process of its own over one store, print what the script prints in one process
without a store (docs/datalog-state-design.md, S1).

  reopened.py --mdatalog PATH [--typed] NAME      steps/NAME.dl, .steps, .out

With --typed the machine is of a type, that each process makes of the program (docs/datalog-memory-design.md, T1).

What is not kept goes on in one process: a supposition's lines are run together, and so is all from the first
`! history` on. The last `! limits` is said again to each process.
"""

# A question leaves its form's rules in the process that was asked, and the next one makes them again: a limit on work is met at another place.
QUESTIONS = {"demand"}

import argparse
import pathlib
import re
import subprocess
import sys
import tempfile


def parts(lines):
    """Numbers of the lines that go to one process together."""
    out, depth, history = [], 0, False
    for n, line in enumerate(lines):
        word = re.match(r"\s*!\s*(\w+)", line)
        word = word[1] if word else ""
        if not (depth or history) or not out:
            out.append([])
        out[-1].append(n)
        depth += word == "suppose"
        depth -= word in ("drop", "keep") and depth > 0
        history = history or word == "history"
    return out


def without_diagnoses(text):
    out, skips = [], False
    for line in text.split("\n"):
        skips = skips and line.startswith("  ")
        if not skips:
            out.append(line)
        skips = skips or line.startswith("refused: a step's work went over")
    return "\n".join(out)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--mdatalog", required=True)
    ap.add_argument("--typed", action="store_true")
    ap.add_argument("name", type=pathlib.Path)
    a = ap.parse_args()
    script = a.name.with_suffix(".steps")
    lines = script.read_text().split("\n")
    want = a.name.with_suffix(".out").read_text()
    got, runs, limits = "", 0, None
    with tempfile.TemporaryDirectory(prefix="reopened-") as d:
        store = pathlib.Path(d) / "store"
        for part in parts(lines):
            if not any(lines[n].strip() and not lines[n].strip().startswith("//") for n in part):
                continue
            # The other lines are empty: what is said has its line's number.
            mine = [lines[n] if n in part else "" for n in range(len(lines))]
            if limits is not None and limits < part[0]:
                mine[limits] = lines[limits]
            for n in part:
                if re.match(r"\s*!\s*limits\s+(levels|work)\s+\d+(\s+(levels|work)\s+\d+)?\s*$|\s*!\s*limits\s*$", lines[n]):
                    limits = n
            one = pathlib.Path(d) / script.name
            one.write_text("\n".join(mine))
            r = subprocess.run([a.mdatalog, a.name.with_suffix(".dl"), "--steps", one, "--store", store] + ["--typed"] * a.typed, capture_output=True, text=True)
            if r.returncode != 0:
                sys.exit(f"lines {part[0] + 1} to {part[-1] + 1}: exit code {r.returncode}\n{r.stdout}{r.stderr}")
            got += r.stdout
            runs += 1
    if a.name.name in QUESTIONS:
        got, want = without_diagnoses(got), without_diagnoses(want)
    if got != want:
        import difflib
        sys.exit("not as in one process:\n" + "".join(difflib.unified_diff(want.splitlines(True), got.splitlines(True), "one", "reopened")))
    print(f"{runs} processes")


main()
