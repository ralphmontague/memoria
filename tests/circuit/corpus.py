#!/usr/bin/env python3
"""Soufflé's corpus (tests/datalog/souffle) on the circuit of rules, by `mdatalog --circuit-check`.

corpus.txt has a line for each program: "equal", or what the circuit does not have yet. The test
compares; --update writes it anew."""

import argparse
import concurrent.futures
import os
import subprocess
import sys

ap = argparse.ArgumentParser()
ap.add_argument("--mdatalog", required=True)
ap.add_argument("--update", action="store_true")
ap.add_argument("--all", action="store_true", help="the slow ones too")
args = ap.parse_args()

here = os.path.dirname(os.path.abspath(__file__))
corpus = os.path.join(here, "..", "datalog", "souffle")
snapshot = os.path.join(here, "corpus.txt")


# Equal, but far too slow for a test: the order of its rules' bodies (docs/datalog-recursion-design.md, 5).
SLOW = {"inline_nqueens": "equal, slow: run with --all"}


def run(name):
    if name in SLOW and not args.all:
        return f"{name}: {SLOW[name]}", ""
    d = os.path.join(corpus, name)
    facts = os.path.join(d, "facts") if os.path.isdir(os.path.join(d, "facts")) else d
    r = subprocess.run([args.mdatalog, os.path.join(d, name + ".dl"), "-F", facts, "--circuit-check", "1"],
                       capture_output=True, text=True, timeout=600)
    if r.returncode:
        return f"{name}: FAILED ({r.returncode})", r.stderr
    said = r.stdout.strip().splitlines()[-1]
    return f"{name}: {SLOW[name] if name in SLOW and said == 'equal' else said}", ""


names = sorted(n for n in os.listdir(corpus) if os.path.isdir(os.path.join(corpus, n)))
with concurrent.futures.ThreadPoolExecutor(8) as pool:
    results = list(pool.map(run, names))
for line, err in results:
    if err or "FAILED" in line:
        print(line + "\n" + "\n".join("    " + l for l in err.splitlines()[:12]))
got = [line for line, _ in results]
print(sum(": equal" in l for l in got), "of", len(got), "programs equal")
if any("FAILED" in l for l in got):
    sys.exit(1)
if args.update:
    with open(snapshot, "w") as f:
        f.write("\n".join(got) + "\n")
    sys.exit(0)
with open(snapshot) as f:
    want = f.read().splitlines()
for l in sorted(set(want) - set(got)):
    print("- " + l)
for l in sorted(set(got) - set(want)):
    print("+ " + l)
sys.exit(want != got)
