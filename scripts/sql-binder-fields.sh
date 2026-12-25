#!/bin/bash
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

# S1, S2 (docs/sql-l4-design.md, "P4 and P5: the way"): the binder names no field of a scalar
# (BExpr) or a relation (Plan), only their get_ and set_ functions; it makes a relation by
# lib/analyze/relation.hpp's makers. Its files are compiled (no code made) with the
# fields private; each use left is a line: FILE:LINE:COL FIELD. Exit status 1 when there is one.
#
# usage: scripts/sql-binder-fields.sh BUILD_DIR [FILE.cpp ...]
#   e.g. scripts/sql-binder-fields.sh build/dev coercion.cpp

set -euo pipefail
build=$1
shift
python3 - "$build" "$@" <<'PY'
import concurrent.futures, json, os, re, shlex, subprocess, sys

build, only = sys.argv[1], sys.argv[2:]
# The row engine's own (the planner, L4's lowering), the makers, and the laws' fingerprints of
# plans name the fields.
ROW_ENGINE = {'row_planner.cpp', 'l4_row.cpp', 'l4_law.cpp', 'relation.cpp',
              'resolutions.cpp'}
units = {}
for c in json.load(open(os.path.join(build, 'compile_commands.json'))):
    name = os.path.basename(c['file'])
    if '/lib/analyze/' in c['file'] and name not in ROW_ENGINE and (not only or name in only):
        units[name] = c

def check(c):
    args = shlex.split(c['command'])
    del args[args.index('-o'):args.index('-o') + 2]
    args += ['-fsyntax-only', '-w', '-DMEMORIA_SQL_PRIVATE_FIELDS', '-fmax-errors=0', '-fno-diagnostics-show-caret',
             '-fdiagnostics-color=never']
    r = subprocess.run(args, cwd=c['directory'], capture_output=True, text=True, env={**os.environ, 'LC_ALL': 'C'})
    return r.returncode, r.stderr

uses, other = set(), []
with concurrent.futures.ThreadPoolExecutor(min(16, os.cpu_count() or 4)) as pool:
    for name, (code, err) in zip(units, pool.map(check, units.values())):
        mine = 0
        for line in err.splitlines():
            m = re.match(r"(.*?/lib/analyze/[^:]+):(\d+):(\d+): error: .*\b(?:BExpr|Plan)::(\w+)' is private within", line)
            if m:
                mine += 1
                uses.add((os.path.relpath(m[1]), int(m[2]), int(m[3]), m[4]))
            elif ' error: ' in line and 'is private within' not in line:
                other.append(line)
for u in sorted(uses):
    print('%s:%d:%d %s' % u)
for line in other:
    print(line, file=sys.stderr)
sys.exit(1 if uses or other else 0)
PY
