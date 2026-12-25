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


"""L3c (docs/sql-l4-design.md): the plans of two builds over the regression inputs compared.

    MEMORIA_SQL_PLANS=a.txt build/dev/tests/unit/memoria_unit_tests "sql m5: L3a*"
    MEMORIA_SQL_PLANS=b.txt build/l4-dev/tests/unit/memoria_unit_tests "sql m5: L3a*"
    scripts/sql-plans-diff.py a.txt b.txt

A plan is its L4 text and what that does not show (keys, collations, marks, shared nodes); a node's address in a key ("#..." of a volatile call, "s..." of a
subquery) is numbered by its first use in the plan. Exit status 1 when a plan differs.
"""

import difflib
import re
import sys

ADDRESS = re.compile(r'(?<=#)\d{9,}|(?<=s)0x[0-9a-f]+')


def plans(path):
    """(statement, plan's text) in order."""
    out = []
    with open(path, errors='replace') as f:
        for line in f:
            if line.startswith('== '):
                out.append((line[3:].rstrip('\n'), []))
            elif out:
                out[-1][1].append(line)
    for at, lines in out:
        seen = {}
        text = ADDRESS.sub(lambda m: '@%d' % seen.setdefault(m[0], len(seen)), ''.join(lines))
        yield at, text


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    a, b = list(plans(sys.argv[1])), list(plans(sys.argv[2]))
    differ = 0
    for (at, x), (bt, y) in zip(a, b):
        if at != bt:
            print('the statements part: %s | %s' % (at, bt))
            differ += 1
            break
        if x != y:
            differ += 1
            if differ <= 20:
                print('== ' + at)
                print(''.join(list(difflib.unified_diff(x.splitlines(True), y.splitlines(True), n=0))[2:12]))
    print('%d and %d plans, %d differ' % (len(a), len(b), differ))
    sys.exit(1 if differ or len(a) != len(b) or not a else 0)


main()
