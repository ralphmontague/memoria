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

# Reeve's costs against PL/pgSQL's (docs/reeve-design.md, 13): instructions:u a turn by perf
# stat, each probe run by msql at two sizes, the difference over the difference of turns.
#
# usage: scripts/reeve-costs.py build/release/dsl-engine/msql [PROBE ..]

import concurrent.futures as cf
import os
import subprocess
import sys
import tempfile

msql = sys.argv[1]; only = sys.argv[2:]
SETUP = """create table road (a int primary key, b text, km int);
insert into road select i, 'x' || i, i % 100 from generate_series(1, 1000) i;
create module b as $reeve$
module b;
pub fn loop_(n: int) -> int { let x = 0; for i in 0..n { x = x + 1; } return x; }
fn one(x: int) -> int { return x + 1; }
pub fn call_(n: int) -> int { let x = 0; for i in 0..n { x = one(x); } return x; }
pub fn query(n: int) -> bigint { let x = 0; for i in 0..n { x = x + value(sql select km from road where a = 7); } return x; }
pub fn param(n: int) -> bigint { let x = 0; for i in 0..n { x = x + value(sql select km from road where a = $i % 1000 + 1); } return x; }
pub fn composed(n: int) -> bigint { let x = 0; for i in 0..n { let q = sql select km from road where a = $i % 1000 + 1; x = x + value(sql select km + 1 from $q); } return x; }
pub fn doc(n: int) -> int { let x = 0; for i in 0..n { let d = @{a: $i, b: "t"}; x = x + d.a - i; } return x; }
pub fn rows_(n: int) -> bigint { let x = 0; for i in 0..n { for r in sql select a, km from road where a <= 100 { x = x + r.km; } } return x; }
pub fn tiny(x: int) -> int { return x + 1; }
$reeve$;
create function p_loop(n int) returns int language plpgsql as $$ declare x int := 0; begin for i in 1..n loop x := x + 1; end loop; return x; end $$;
create function p_one(x int) returns int language plpgsql as $$ begin return x + 1; end $$;
create function p_call(n int) returns int language plpgsql as $$ declare x int := 0; begin for i in 1..n loop x := p_one(x); end loop; return x; end $$;
create function p_query(n int) returns bigint language plpgsql as $$ declare x bigint := 0; begin for i in 1..n loop x := x + (select km from road where a = 7); end loop; return x; end $$;
create function p_param(n int) returns bigint language plpgsql as $$ declare x bigint := 0; begin for i in 1..n loop x := x + (select km from road where a = i % 1000 + 1); end loop; return x; end $$;
create function p_rows(n int) returns bigint language plpgsql as $$ declare x bigint := 0; r record; begin for i in 1..n loop for r in select a, km from road where a <= 100 loop x := x + r.km; end loop; end loop; return x; end $$;
"""
P = {  # name: (reeve, plpgsql, turns, items a turn)
 "loop": ("select b.loop_({n})", "select p_loop({n})", 1000000, 1),
 "call": ("select b.call_({n})", "select p_call({n})", 200000, 1),
 "query, fixed": ("select b.query({n})", "select p_query({n})", 20000, 1),
 "query, a parameter": ("select b.param({n})", "select p_param({n})", 20000, 1),
 "query, composed": ("select b.composed({n})", None, 20000, 1),
 "a document": ("select b.doc({n})", None, 100000, 1),
 "a row of a query": ("select b.rows_({n})", "select p_rows({n})", 2000, 100),
 "called from SQL": ("select sum(b.tiny(i)) from generate_series(1, {n}) i", "select sum(p_one(i)) from generate_series(1, {n}) i", 100000, 1),
}
def count(sql):
    with tempfile.NamedTemporaryFile("w", suffix=".sql", delete=False) as f: f.write(SETUP + sql + ";\n")
    with tempfile.NamedTemporaryFile(delete=False) as st: pass
    try:
        with open(f.name) as inp:
            r = subprocess.run(["perf", "stat", "-x,", "-e", "instructions:u", "-o", st.name, "--", msql], stdin=inp, capture_output=True, text=True, timeout=55)
        if r.returncode or "ERROR" in r.stderr + r.stdout: return None, (r.stderr + r.stdout)[-400:]
        return next(int(l.split(",")[0]) for l in open(st.name) if "instructions" in l), r.stdout.strip()[-20:]
    finally: os.unlink(f.name); os.unlink(st.name)
jobs = {}
with cf.ThreadPoolExecutor(8) as ex:
    for name, (r, p, n, k) in P.items():
        if only and name not in only: continue
        for lang, q in (("reeve", r), ("plpgsql", p)):
            if q: jobs[name, lang] = [ex.submit(count, q.format(n=m)) for m in (n // 10, n)] + [n - n // 10, k]
    for (name, lang), (a, b, d, k) in jobs.items():
        (x, _), (y, e) = a.result(), b.result()
        print(f"{name:22} {lang:8} " + (f"{(y - x) / d / k:12,.0f}" if x and y else "failed: " + str(e)), flush=True)
