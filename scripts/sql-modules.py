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

"""The SQL engine's module graph (docs/sql-architecture-design.md, A5; M1).

Every file of dsl-engine/sql (lib/, include/memoria/sql/, the generated parsers)
belongs to one module. A module may use only itself and the modules below it.
Two checks:

  includes  an #include from a file of module M of a header of module N needs
            N <= M;
  symbols   (with --objects DIR) an undefined symbol of M's objects must be
            defined (strongly or weakly) by M or a module below it.

usage: sql-modules.py SQL_DIR [--objects OBJ_DIR] [--matrix]
  SQL_DIR  dsl-engine/sql; OBJ_DIR  the MemoriaSql target's object directory
  (build/<preset>/dsl-engine/sql/CMakeFiles/MemoriaSql.dir).
Exit status 1 and one line a violation, in the modules' terms, when the graph is broken.
"""

import argparse
import fnmatch
import os
import re
import subprocess
import sys
from collections import defaultdict

# The modules, lowest first (A5, with sql-exec below sql-analyze until M5).
ORDER = ['sql-ir', 'sql-types', 'sql-front', 'sql-catalog', 'sql-exec', 'sql-analyze',
         'engine-datalog', 'sql-storage', 'sql-session']

# A file's module: the first pattern that matches its path, relative to SQL_DIR
# (a generated parser: gen/<name>). 'umbrella' is engine.hpp while it lasts (E1, E2):
# reported by the includes check, never a module.
MODULES = [
    ('umbrella', ['lib/engine.hpp']),
    ('sql-ir', ['include/memoria/sql/ast.hpp', 'lib/tom_read.hpp']),
    ('sql-front', ['lib/front/*', 'include/memoria/sql/parser.hpp', 'lib/sql_lower.cpp', 'lib/plpgsql.cpp', 'lib/plpgsql.hpp',
                   'lib/datalog.cpp', 'include/memoria/sql/datalog.hpp', 'include/memoria/sql/datalog_state.hpp',
                   'lib/dl_state.hpp', 'gen/datalog_parser*', 'gen/sql_parser*']),
    ('sql-catalog', ['lib/catalog/*', 'lib/extensions.cpp', 'lib/ts_catalog.cpp']),
    ('sql-exec', ['lib/exec/*', 'lib/relation.*', 'lib/eval.cpp', 'lib/exec.cpp', 'lib/jit.cpp', 'lib/rows.cpp', 'lib/rows.hpp',
                  'lib/spill.cpp', 'lib/spill.hpp', 'lib/external_sort.*', 'lib/explain.cpp', 'lib/functions.cpp',
                  'lib/native_call.cpp', 'lib/native_functions.cpp', 'include/memoria/sql/functions.hpp',
                  'lib/external.cpp', 'lib/json_ops.*', 'lib/jsonpath_exec.cpp', 'lib/dl_eval.cpp',
                  # built-in functions that take the statement (Ctx)
                  'lib/pg_regex.cpp', 'lib/pg_tsearch.*', 'lib/pg_trgm.*', 'lib/pg_varbit.*',
                  # GIN's operator classes: pg_trgm's and tsvector's are the ports'
                  'lib/gin.*',
                  # a row's partition, the leaves a read takes
                  'lib/partition_rows.cpp']),
    # The catalog's texts and trees that bind expressions (an index's, a view's,
    # a partition bound's) and a table from its DDL, until the catalog keeps
    # them resolved (M3); sql-exec calls them through AnalyzeOps (2.5 of
    # docs/sql-catalog-split-design.md).
    ('sql-analyze', ['lib/binder/*', 'lib/partition.cpp', 'lib/catalog_relations.cpp', 'lib/storage/table_def.*',
                     'lib/sequence.cpp']),
    ('engine-datalog', ['lib/datalog_engine.cpp', 'include/memoria/sql/datalog_engine.hpp']),
    ('sql-storage', ['lib/storage/*']),
    ('sql-session', ['lib/session/*', 'lib/plpgsql_exec.cpp', 'lib/cursor.cpp', 'lib/copy.*',
                     'lib/extensions.cpp', 'include/memoria/sql/database.hpp', 'include/memoria/sql/embedded.hpp',
                     'include/memoria/sql/inspect.hpp', 'include/memoria/sql/capi.h']),
    # The rest: values, types and their functions (jsonpath's and GIN's too),
    # text search's objects, the run-time parameters, PostgreSQL's ports.
    ('sql-types', ['lib/types/*', 'lib/*', 'gen/jsonpath_parser*', 'include/memoria/sql/*']),
]


def module_of(path):
    for mod, pats in MODULES:
        if any(fnmatch.fnmatch(path, p) for p in pats):
            return mod
    return None


def rank(mod):
    return ORDER.index(mod)


def sources(sql_dir):
    for root in ('lib', 'include/memoria/sql'):
        for dirpath, _, names in os.walk(os.path.join(sql_dir, root)):
            for n in names:
                if n.endswith(('.cpp', '.hpp', '.h', '.inc', '.c')):
                    yield os.path.relpath(os.path.join(dirpath, n), sql_dir)


def resolve(sql_dir, src, inc):
    """The file an #include names, relative to SQL_DIR, or None when outside."""
    cand = [os.path.normpath(os.path.join(os.path.dirname(src), inc)), os.path.join('lib', inc)]
    if inc.startswith('memoria/sql/'):
        cand.append(os.path.join('include', inc))
    for c in cand:
        if os.path.isfile(os.path.join(sql_dir, c)):
            return c
    return None


def check_includes(sql_dir):
    bad = []
    edges = defaultdict(int)
    for src in sorted(sources(sql_dir)):
        m = module_of(src)
        if m is None or m == 'umbrella':
            continue
        with open(os.path.join(sql_dir, src), errors='replace') as f:
            for ln, line in enumerate(f, 1):
                mm = re.match(r'\s*#\s*include\s*[<"]([^>"]+)[>"]', line)
                if not mm:
                    continue
                dst = resolve(sql_dir, src, mm.group(1))
                n = module_of(dst) if dst else None
                if n is None or n == m:
                    continue
                edges[(m, n)] += 1
                if n == 'umbrella' or rank(n) > rank(m):
                    bad.append(f'{src}:{ln}: includes {dst}: {m} may not use {n}')
    return bad, edges


def nm(path, *flags):
    out = subprocess.run(['nm', '--format=just-symbols', *flags, path], capture_output=True, text=True)
    return set(out.stdout.split())


def check_symbols(sql_dir, obj_dir):
    defined = defaultdict(set)   # symbol -> modules
    undefined = []               # (module, object, symbol)
    for dirpath, _, names in os.walk(obj_dir):
        for n in names:
            if not n.endswith('.o'):
                continue
            path = os.path.join(dirpath, n)
            rel = os.path.relpath(path, obj_dir)[:-2]   # lib/x.cpp, gen/x.cpp
            m = module_of(rel)
            if m is None or m == 'umbrella':
                continue
            if rel.startswith('lib/') and not os.path.isfile(os.path.join(sql_dir, rel)):
                continue   # a stale object: its source is gone
            for s in nm(path, '--defined-only'):
                defined[s].add(m)
            for s in nm(path, '--undefined-only'):
                undefined.append((m, rel, s))
    bad = []
    edges = defaultdict(int)
    for m, rel, s in undefined:
        mods = defined.get(s)
        if not mods or m in mods:
            continue   # outside the library, or its own
        low = min(mods, key=rank)
        edges[(m, low)] += 1
        if rank(low) > rank(m):
            dem = subprocess.run(['c++filt', s], capture_output=True, text=True).stdout.strip()
            bad.append(f'{rel}: uses {dem}, defined in {", ".join(sorted(mods, key=rank))}: {m} may not use {low}')
    return bad, edges


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('sql_dir')
    ap.add_argument('--objects')
    ap.add_argument('--matrix', action='store_true', help='print the edges between modules and their counts')
    a = ap.parse_args()
    bad, edges = check_includes(a.sql_dir)
    if a.objects:
        b2, e2 = check_symbols(a.sql_dir, a.objects)
        bad += b2
        for k, v in e2.items():
            edges[k] += v
    if a.matrix:
        for (m, n), c in sorted(edges.items(), key=lambda x: (rank(x[0][0]) if x[0][0] in ORDER else -1, x[0][1])):
            mark = '  UP' if n == 'umbrella' or rank(n) > rank(m) else ''
            print(f'{m:16} -> {n:16} {c:6}{mark}')
    for b in bad:
        print(b)
    if bad:
        print(f'{len(bad)} uses against the module graph (docs/sql-architecture-design.md, A5)', file=sys.stderr)
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
