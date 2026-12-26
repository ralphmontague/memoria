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

"""A model's session (mcp.jsonl), each call a server of its own over one store, which is killed (SIGKILL) as soon as it
has answered, gets the answers of mcp.expected.jsonl (docs/datalog-state-design.md, S2 and 8).

  mcp_killed.py --mdatalog PATH

What is not kept goes on in one server: all from the first call about the history or a supposition on. The last
`limits` is said again to each server.
"""

import argparse
import json
import pathlib
import re
import subprocess
import sys
import tempfile

SESSION = {"what_if", "suppose", "drop", "keep", "differs", "history", "back", "forward"}


def alike(line):
    """But for what a server of its own cannot know: how many texts were added that nothing is left of, how many steps are kept."""
    return re.sub(r"\badd\d+:", "add:", re.sub(r'\\"kept\\":\d+', '"kept"', line))


def serve(mdatalog, store, first, calls):
    """The answers, line by line; the server is killed after the last."""
    p = subprocess.Popen([mdatalog, "--mcp", "--store", store], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
    out = []
    try:
        for m in first + calls:
            p.stdin.write(json.dumps(m) + "\n")
            p.stdin.flush()
            if "id" in m:
                line = p.stdout.readline()
                if not line:
                    sys.exit(f"no answer to {json.dumps(m)}")
                if m in calls:
                    out.append(line)
    finally:
        p.kill()
        p.wait()
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--mdatalog", required=True)
    a = ap.parse_args()
    here = pathlib.Path(__file__).parent
    session = [json.loads(line) for line in (here / "mcp.jsonl").read_text().splitlines()]
    want = {json.loads(line)["id"]: line + "\n" for line in (here / "mcp.expected.jsonl").read_text().splitlines()}
    hello = [m for m in session if m["method"] != "tools/call"]
    calls = [m for m in session if m["method"] == "tools/call"]
    name = lambda m: m["params"]["name"]
    till = next((i for i, m in enumerate(calls) if name(m) in SESSION), len(calls))
    limits, wrong, servers = [], [], 0
    with tempfile.TemporaryDirectory(prefix="mcp-killed-") as d:
        for part in [[m] for m in calls[:till]] + [calls[till:]]:
            for m, got in zip(part, serve(a.mdatalog, pathlib.Path(d) / "store", hello + limits, part)):
                if name(m) == "history" or m["params"]["arguments"].get("steps") == 1000:
                    continue
                if alike(got) != alike(want[m["id"]]):
                    wrong.append(f"call {m['id']}, {json.dumps(m['params'])}\nwant {want[m['id']]}got  {got}")
                if name(m) == "limits":
                    limits = [m]
            servers += 1
    if wrong:
        sys.exit("\n".join(wrong))
    print(f"{servers} servers")


main()
