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

# Views over columns of every type, with values that are equal and look otherwise (1.0 and 1.00, -0 and 0, 1 mon and 30 days),
# that are at the ends of their types, or are no numbers (series 14, R4: docs/datalog-views-review.md). Each view is an incremental
# one, of an SQL query or of a Datalog program; after some of the changes its rows are its query's. Rows are compared as texts
# where a query has one answer, by the engine's equality where any of equal values may be shown.
#
#   view_values.py MSQL [--seeds A:B] [--type TYPE] [--keep DIR]

import argparse
import concurrent.futures
import os
import random
import subprocess
import sys
import tempfile

# Type: its values, whether it is compared, has min and max, has sum and avg.
NUM = ["0", "-0", "1", "-1", "2"]
T = {
 "boolean": (["true", "false"], 1, 0, 0),
 "int2": (NUM + ["32767", "-32768"], 1, 1, 1),
 "int4": (NUM + ["2147483647", "-2147483648"], 1, 1, 1),
 "int8": (NUM + ["9223372036854775807", "-9223372036854775808"], 1, 1, 1),
 "float4": (NUM + ["NaN", "inf", "-inf", "0.1", "1e-45", "3.4028235e38", "16777217"], 1, 1, 1),
 "float8": (NUM + ["NaN", "inf", "-inf", "0.1", "5e-324", "1.7976931348623157e308", "9007199254740993"], 1, 1, 1),
 "numeric": (NUM + ["NaN", "inf", "-inf", "0.1", "0.10", "0.000", "1.0", "1.00", "1e-100", "12345678901234567890123.4500", "9223372036854775808", "10", "1e1", "100000000", "-0.00", "9" * 400, "1e-1000"], 1, 1, 1),
 "numeric(12,3)": (NUM + ["NaN", "0.1", "0.100", "999999999.999", "-999999999.999", "0.0004"], 1, 1, 1),
 "numeric(3,-2)": (["100", "200", "0", "-100", "NaN", "49"], 1, 1, 1),
 "char(4)": (["", " ", "a", "a ", "ab  ", "b", "é", "abcd", "\t"], 1, 1, 0),
 "varchar(4)": (["", " ", "a", "a ", "ab  ", "b", "é", "abcd", "\t"], 1, 1, 0),
 "text": (["", " ", "a", "a ", "A", "b", "é", "e\u0301", "a\nb", "NULL", "'", '"', "\\", "x" * 3000, "x" * 2999 + "y", "\U0001f600"], 1, 1, 0),
 "text COLLATE \"C\"": (["", " ", "a", "a ", "A", "b", "é", "Z"], 1, 1, 0),
 "text[] COLLATE ci": (["{}", "{a}", "{A}", "{a,b}", "{NULL}", "{A,B}", "{é}", "{É}", "{{a}}"], 1, 0, 0),
 "text COLLATE ci": (["", " ", "a", "a ", "A", "b", "B", "é", "É"], 1, 1, 0),
 "name": (["", " ", "a", "A", "x" * 63], 1, 0, 0),
 "\"char\"": (["", "a", "b", " "], 1, 0, 0),
 "bytea": (["", "\\x00", "\\x0000", "\\xff", "\\x61", "abc"], 1, 1, 0),
 "date": (["2000-01-01", "4713-01-01 BC", "5874897-12-31", "infinity", "-infinity", "1970-01-01", "0001-12-31 BC", "2024-02-29"], 1, 1, 0),
 "time": (["00:00", "24:00", "23:59:59.999999", "12:00", "00:00:00.000001"], 1, 1, 0),
 "timestamp": (["2000-01-01", "4713-01-01 BC", "294276-12-31 23:59:59.999999", "infinity", "-infinity", "1999-12-31 23:59:59.999999"], 1, 1, 0),
 "timestamptz": (["2000-01-01+00", "2000-01-01 03:00+03", "4713-01-01 BC", "294276-12-31 23:59:59.999999+00", "infinity", "-infinity"], 1, 1, 0),
 "interval": (["0", "1 mon", "30 days", "720 hours", "1 day", "24 hours", "-1 day", "1 year", "360 days", "infinity", "-infinity", "1 mon -30 days", "17800000 years", "-17800000 years", "0.000001 s"], 1, 1, 1),
 "uuid": (["00000000-0000-0000-0000-000000000000", "ffffffff-ffff-ffff-ffff-ffffffffffff", "a0eebc99-9c0b-4ef8-bb6d-6bb9bd380a11"], 1, 0, 0),
 "json": (["{}", "[]", "null", "1.0", "1.00", "{\"a\":1, \"a\":2}", "\"x\"", " 1 "], 0, 0, 0),
 "jsonb": (["{}", "[]", "null", "1.0", "1.00", "1", "0", "-0", "-0.0", "{\"a\":1, \"a\":2}", "{\"a\":2.0}", "\"x\"", "\"\"", "[1,2]", "[1.0,2]", "[[]]", "true", "1e2", "100"], 1, 0, 0),
 "int4[]": (["{}", "{1}", "{1,2}", "{NULL}", "{{1,2}}", "{{1},{2}}", "[0:1]={1,2}", "{1,NULL}"], 1, 1, 0),
 "text[]": (["{}", "{a}", "{\"\"}", "{NULL}", "{\"NULL\"}", "{a,b}", "{\"a,b\"}"], 1, 1, 0),
 "numeric[]": (["{}", "{1.0}", "{1.00}", "{1}", "{NaN}", "{0,-0}", "{0.0,0}"], 1, 1, 0),
 "float8[]": (["{}", "{0}", "{-0}", "{NaN}", "{inf}", "{1,2}"], 1, 1, 0),
 "int4range": (["empty", "[1,2]", "[1,3)", "(,)", "(,1)", "[1,)", "(0,3)", "[1,1]"], 1, 1, 0),
 "numrange": (["empty", "[1.0,2]", "[1.00,2.0]", "(,)", "[1,1]", "(1,1.0]"], 1, 1, 0),
 "daterange": (["empty", "[2000-01-01,infinity]", "[2000-01-01,infinity)", "[2000-01-01,]", "(,)"], 1, 1, 0),
 "int4multirange": (["{}", "{[1,2]}", "{[1,2),[2,3)}", "{(,)}", "{[1,2),[5,6)}"], 1, 0, 0),
 "bit(3)": (["000", "101", "111"], 1, 0, 0),
 "varbit": (["", "0", "00", "1", "10", "101010101"], 1, 0, 0),
 "tsvector": (["", "a", "a b", "'a':1A 'b':2", "a:1"], 1, 0, 0),
 "tsquery": (["", "a", "a & b", "!a"], 1, 0, 0),
 "mood": (["sad", "ok", "happy"], 1, 1, 0),
 "posnum": (["1.0", "1.00", "2", "0.5"], 1, 1, 1),
 "pair": (["(1,1.0)", "(1,1.00)", "(,)", "(1,)", "(,0)", "(2,NaN)"], 1, 0, 0),
 "pair[]": (["{}", "{\"(1,1.0)\"}", "{\"(1,1.00)\"}", "{NULL}"], 1, 0, 0),
 "oid": (["0", "1", "4294967295"], 1, 1, 0),
}

# What a program takes, and its name there.
PROGRAM = {"boolean": "boolean", "date": "date", "time": "time", "timestamp": "timestamp", "timestamptz": "timestamptz", "uuid": "uuid",
           "numeric": "numeric", "numeric(12,3)": "numeric", "int2": "number", "int4": "number", "int8": "number",
           "float4": "float", "float8": "float", "text": "symbol", "varchar(4)": "symbol", 'text COLLATE "C"': "symbol"}
ORDERED = ("number", "float", "symbol", "date", "time", "timestamp", "timestamptz")


def lit(v):
    return "NULL" if v is None else "'" + v.replace("'", "''") + "'"


def queries(t, ty, r):
    """(name, SQL query, how it is compared: text, eq or near)"""
    vals, order, minmax, sums = T[ty]
    array = "v" if "[]" in ty else "ARRAY[v, w]"
    yield f"SELECT id, v, w FROM {t}", "text"
    yield f"SELECT v::text AS v, count(*) AS n FROM {t} GROUP BY 1", "eq" if " ci" in ty else "text"
    yield f"SELECT a.id AS i, b.id AS j, a.v, b.w FROM {t} a LEFT JOIN {t} b ON a.g = b.id", "text"
    yield (f"SELECT id, coalesce(v, w) AS c, CASE WHEN g > 1 THEN v ELSE w END AS k, v IS NULL AS z, {array}::text AS a, ROW(v, w)::text AS rw "
           f"FROM {t}"), "text"
    yield f"SELECT g, count(v) AS c, count(*) AS n FROM {t} GROUP BY g", "text"
    if order:
        yield f"SELECT v, count(*) AS n, count(w) AS cw FROM {t} GROUP BY v", "eq"
        yield f"SELECT DISTINCT v, w FROM {t}", "eq"
        for op in ("UNION", "INTERSECT", "EXCEPT", "INTERSECT ALL", "EXCEPT ALL"):
            yield f"SELECT v FROM {t} {op} SELECT w FROM {t}", "eq"
        yield f"SELECT a.id AS i, b.id AS j FROM {t} a JOIN {t} b ON a.v = b.w", "text"
        yield f"SELECT a.id AS i, b.id AS j, b.v FROM {t} a LEFT JOIN {t} b ON a.v = b.v AND a.g <> b.g", "text"
        yield f"SELECT a.id AS i, b.id AS j FROM {t} a FULL JOIN {t} b ON a.v = b.w AND a.w = b.v", "text"
        yield f"SELECT id FROM {t} a WHERE NOT EXISTS (SELECT 1 FROM {t} b WHERE b.w = a.v)", "text"
        yield f"SELECT id FROM {t} a WHERE v IN (SELECT w FROM {t})", "text"
        yield f"SELECT id FROM {t} a WHERE v NOT IN (SELECT w FROM {t} WHERE w IS NOT NULL)", "text"
        yield f"SELECT id, v = w AS e, v < w AS l, v >= w AS ge, v IS DISTINCT FROM w AS d FROM {t}", "text"
        yield f"SELECT g, count(DISTINCT v) AS n FROM {t} GROUP BY g", "text"
        yield f"SELECT id FROM {t} WHERE v = {lit(r.choice(vals))}", "text"
        yield f"SELECT id FROM {t} WHERE v > {lit(r.choice(vals))} OR w IN ({lit(r.choice(vals))}, {lit(r.choice(vals))})", "text"
        yield f"SELECT id, (SELECT count(*) FROM {t} b WHERE b.v = a.w) AS n FROM {t} a", "text"
    if minmax:
        yield f"SELECT g, min(v) AS a, max(v) AS b, max(w) FILTER (WHERE v IS NOT NULL) AS c FROM {t} GROUP BY g", "eq"
        yield f"SELECT min(v) AS a, max(w) AS b FROM {t}", "eq"
        yield f"SELECT v, max(w) AS b FROM {t} GROUP BY v HAVING count(*) > 1", "eq"
    if sums:
        how = "near" if ty.startswith("float") else "text"
        yield f"SELECT g, count(*) AS n, sum(v) AS s FROM {t} GROUP BY g", how
        yield f"SELECT avg(v) AS a, sum(w) AS s FROM {t}", how
    if ty == "boolean":
        yield f"SELECT g, bool_and(v) AS a, bool_or(w) AS o, every(w) AS e FROM {t} GROUP BY g", "text"


def programs(t, ty):
    """(program, the SQL query with the same rows, if there is one)"""
    pt = PROGRAM.get(ty)
    if not pt:
        return
    src = f".table {t}(id, g or 0, v not null, w not null)"
    q = f"(SELECT * FROM {t} WHERE v IS NOT NULL AND w IS NOT NULL)"
    yield (f"{src} .decl r(i: number, j: number) .output r r(i, j) :- {t}(i, _, x, _), {t}(j, _, _, x).",
           f"SELECT a.id, b.id FROM {q} a JOIN {q} b ON a.v = b.w")
    yield (f"{src} .decl r(i: number) .output r r(i) :- {t}(i, _, x, _), !{t}(_, _, _, x).",
           f"SELECT id FROM {q} a WHERE NOT EXISTS (SELECT 1 FROM {q} b WHERE b.w = a.v)")
    yield (f"{src} .decl r(i: number, n: number) .output r r(i, n) :- {t}(i, _, x, _), n = count : {{ {t}(_, _, x, _) }}.",
           f"SELECT id, (SELECT count(*) FROM {q} b WHERE b.v = a.v) FROM {q} a")
    yield (f"{src} .decl r(i: number, j: number) .output r r(i, j) :- {t}(i, _, _, x), {t}(j, _, x, _). r(i, k) :- r(i, j), r(j, k).", None)
    yield (f"{src} .decl r(x: {pt}, y: {pt}) .output r r(x, y) :- {t}(_, _, x, y). r(y, x) :- r(x, y).", None)
    if pt in ORDERED:
        for op, sql in ("<", "<"), (">=", ">="), ("=", "="), ("!=", "<>"):
            yield f"{src} .decl r(i: number) .output r r(i) :- {t}(i, _, x, y), x {op} y.", f"SELECT id FROM {q} a WHERE v {sql} w"


# What views of a type cannot have, and are refused: the text of a date depends on a setting, that of an enum on a RENAME; ranges have
# no min and max here.
def refused(error):
    return ("an incremental materialized view cannot have" in error or "function min(" in error or "function max(" in error)


def script(ty, seed):
    r = random.Random(f"{seed} {ty}")
    vals = T[ty][0]
    out = ["CREATE COLLATION ci (provider = icu, locale = 'und-u-ks-level2', deterministic = false);",
           "CREATE TYPE mood AS ENUM ('sad', 'ok', 'happy'); CREATE DOMAIN posnum AS numeric CHECK (VALUE > 0); CREATE TYPE pair AS (a int, b numeric);",
           "SET timezone = 'UTC';", f"CREATE TABLE t(id int PRIMARY KEY, g int, v {ty}, w {ty});"]
    views = [(f"v{i}", q, how) for i, (q, how) in enumerate(queries("t", ty, r))]
    for name, q, _ in views:
        out.append(f"\\echo @make {name}\nCREATE MATERIALIZED VIEW {name} WITH (incremental = true) AS {q};")
    for i, (p, q) in enumerate(programs("t", ty)):
        out.append(f"\\echo @make p{i}\nCREATE VIEW p{i}_c AS DATALOG $$ {p} $$;")
        out.append(f"CREATE MATERIALIZED VIEW p{i} WITH (incremental = true) AS DATALOG $$ {p} $$;")
        views.append((f"p{i}", f"TABLE p{i}_c", "eq"))
        if q:
            views.append((f"p{i}", q, "text"))
    checks, ids, done = {}, [], []
    for step in range(12):
        value = lambda: lit(None if r.random() < 0.15 else r.choice(vals))
        x = r.random()
        if x < 0.5 or not ids:
            new = [len(done) * 10 + i for i in range(r.randint(1, 5))]
            ids += new
            s = "INSERT INTO t VALUES " + ", ".join(f"({i}, {r.randint(0, 3)}, {value()}, {value()})" for i in new)
        elif x < 0.75:
            s = f"UPDATE t SET {r.choice('vw')} = {value()} WHERE id = {r.choice(ids)}"
        elif x < 0.85:
            s = f"UPDATE t SET v = w, w = v WHERE g = {r.randint(0, 3)}"
        else:
            s = f"DELETE FROM t WHERE id % 3 = {r.randint(0, 2)}"
        done.append(s)
        out.append(f"\\echo @do\n{s};")
        if step % 3 != 2:
            continue
        for name, q, how in views:
            n = len(checks)
            checks[n] = (name, q, how, list(done))
            if how == "eq":
                out.append(f"\\echo @view {n}\nSELECT 'more', x::text FROM (SELECT * FROM {name} EXCEPT ALL (SELECT * FROM ({q}) y)) x;")
                out.append(f"\\echo @query {n}\nSELECT 'less', x::text FROM (SELECT * FROM ({q}) y EXCEPT ALL SELECT * FROM {name}) x;")
            else:
                out.append(f"\\echo @view {n}\nSELECT x::text FROM {name} x ORDER BY 1;\n\\echo @query {n}\nSELECT x::text FROM ({q}) x ORDER BY 1;")
    return "\n".join(out) + "\n\\echo @end\n", checks


def near(a, b):
    """The same numbers but for the last digits of a sum, which are of the order it was made in."""
    if len(a) != len(b):
        return False
    for x, y in zip(a, b):
        for p, q in zip(x.strip("()").split(","), y.strip("()").split(",")):
            if p != q and not (p and q and abs(float(p) - float(q)) <= 1e-6 * max(1, abs(float(p)))):
                return False
    return True


def run(msql, ty, seed, keep):
    text, checks = script(ty, seed)
    name = f"values_{seed}_{''.join(c if c.isalnum() else '_' for c in ty)}.sql"
    path = os.path.join(keep, name)
    with open(path, "w") as f:
        f.write(text)
    p = subprocess.run([msql, "-X", "-A", "-t", "-q", "-f", path], capture_output=True, text=True, errors="replace")
    blocks, at = {}, None
    for line in p.stdout.split("\n"):
        if line.startswith("@"):
            at = blocks.setdefault(line, [])
        elif at is not None:
            at.append(line)
    lines = text.split("\n")
    errors, absent, failed = [], set(), set()
    for e in p.stderr.split("\n"):
        if "runtime error:" in e or "AddressSanitizer" in e:
            errors.append(e)
        if "ERROR:" not in e:
            continue
        n = int(e.split(".sql:")[1].split(":")[0]) - 1
        mark = next((x for x in reversed(lines[:n + 1]) if x.startswith("\\echo @")), "")[6:]
        if mark.startswith("@make") and refused(e):
            absent.add(mark.split()[1])
        elif mark.startswith(("@view", "@query")):
            failed.add(int(mark.split()[1]))
        elif mark.startswith("@do") and "out of range" in e:
            pass                                 # a sum over the end of its type is the statement's error
        else:
            errors.append(e)
    if p.returncode or "@end" not in blocks:
        errors.append(f"msql ended with {p.returncode}: {p.stderr[-500:]}")
    compared = rows = 0
    for n, (view, q, how, done) in checks.items():
        if view in absent:
            continue
        a, b = blocks.get(f"@view {n}", []), blocks.get(f"@query {n}", [])
        if n in failed:
            if how == "near" and not b:
                continue                         # the query overflows on its way, with the rows in this order
            errors.append(f"{view} [{q}] or its query failed")
            continue
        compared += 1
        rows += any(b)
        if a != b and not (how == "near" and near(a, b)) if how != "eq" else any(a + b):
            errors.append(f"{view} [{q}]\n  the view : {[x for x in a if x not in b][:8]}\n  the query: {[x for x in b if x not in a][:8]}\n  after    : "
                          + ";\n             ".join(done[-3:]))
            break
    if errors:
        errors.insert(0, f"{ty}, seed {seed}: {path}")
    else:
        os.unlink(path)
    return compared, rows, errors


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("msql")
    ap.add_argument("--seeds", default="1:3")
    ap.add_argument("--type", action="append")
    ap.add_argument("--keep", help="where the scripts that failed are left")
    a = ap.parse_args()
    first, last = map(int, a.seeds.split(":"))
    keep = a.keep or tempfile.mkdtemp(prefix="view_values_")
    os.makedirs(keep, exist_ok=True)
    compared = rows = bad = 0
    with concurrent.futures.ThreadPoolExecutor(min(8, os.cpu_count() or 1)) as pool:
        for c, n, errors in pool.map(lambda x: run(a.msql, x[0], x[1], keep), [(ty, s) for s in range(first, last) for ty in a.type or T]):
            compared, rows, bad = compared + c, rows + n, bad + bool(errors)
            if errors:
                print("FAIL " + "\n".join(errors))
    if not a.keep and not bad:
        os.rmdir(keep)
    print(f"{len(a.type or T)} types, seeds {a.seeds}: {compared} comparisons, {rows} of them with rows, {bad} runs that failed")
    # A law that compares nothing holds always.
    return 1 if bad or (not a.type and rows < 20 * len(T)) else 0


sys.exit(main())
