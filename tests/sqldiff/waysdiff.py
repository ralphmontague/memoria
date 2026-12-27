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

# Series 14, R9 (docs/datalog-views-review.md): a query gives the same rows whatever way it
# is run. Each random query (sqldiff.py's or, --deep, deepgen.py's) runs on msqld as it
# is, and as a view (temporary and stored), the stored view's text (pg_get_viewdef), a
# WITH query (materialized and not), a FROM item (plain and LATERAL), a prepared statement
# (with its literals as parameters too), a cursor, the bodies of an SQL and of a PL/pgSQL
# function, CREATE TABLE AS, a materialized view and with a small work_mem. The first
# queries of a seed that a view may be kept up to date for are incremental views, which are
# compared with their queries after changes of the tables. No PostgreSQL: sqldiff.py has it.
#
#   waysdiff.py --msqld PATH [--seeds A:B] [--queries N] [--store memory|swmr|oltp] [--deep] [--show N]
#
# Exit status 1 when a way differs.

import argparse
import collections
import os
import random
import re
import shutil
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import deepgen  # noqa: E402
import sqldiff  # noqa: E402

TYPES = {16: "bool", 20: "int8", 21: "int2", 23: "int4", 25: "text", 700: "float4", 701: "float8", 1043: "varchar", 1082: "date",
         1114: "timestamp", 1184: "timestamptz", 1186: "interval", 1700: "numeric", 1000: "bool[]", 1005: "int2[]", 1007: "int4[]",
         1009: "text[]", 1015: "varchar[]", 1016: "int8[]", 1022: "float8[]", 1115: "timestamp[]", 1182: "date[]", 1187: "interval[]",
         1231: "numeric[]", 3802: "jsonb"}
RECORD = 2249
LITERAL = re.compile(r"(-?\d+)::(int8|int2)\b|(-?[\d.]+)::numeric\b|('[^']*')::varchar\b|(date|timestamp|interval) ('[^']*')|"
                     r"(?<![\w.$'])(-?[\d.]+|'Infinity'|'NaN')::float8\b")


def library(msqld, work):
    """msqld_test.py's names, its tests not run."""
    path = os.path.join(HERE, "..", "msqld", "msqld_test.py")
    src = open(path).read()
    ns = {"__name__": "waysdiff_client"}
    argv, sys.argv = sys.argv, [sys.argv[0], msqld, work]
    exec(compile(src[:src.rindex("\nmain()")], path, "exec"), ns)
    sys.argv = argv
    return ns


class Session:
    def __init__(self, ns, port, database):
        self.c = ns["Client"](port, user="postgres", params={"database": database})
        self.c.sock.settimeout(300)

    def run(self, sql):
        """(error or None, the rows of the last statement that gives rows, their types)"""
        results, e = self.c.query(sql)
        if e:
            return (e.fields["C"], e.fields["M"]), [], None
        last = [x for x in results if x[0]]
        if not last:
            return None, [], None
        rows = ["|".join("\\N" if v is None else v.decode() if isinstance(v, bytes) else str(v) for v in row) for row in last[-1][1]]
        return None, rows, [c[1] for c in last[-1][0]]

    def must(self, sql):
        e = self.run(sql)[0]
        if e:
            raise RuntimeError("%s: %s" % (sql[:200], e))


def differs(a, b, ordered, any_scale):
    if a[0] and b[0]:
        return None
    if a[0] or b[0]:
        # A data error is where an expression is evaluated.
        e = a[0] or b[0]
        return None if e[0].startswith("22") else "%s %s" % e
    x, y = a[1], b[1]
    if any_scale:
        x, y = sqldiff.scale_free(x), sqldiff.scale_free(y)
    if not ordered:
        x, y = sorted(x), sorted(y)
    if x == y:
        return None
    return "%d rows and %d: only here %s, only there %s" % (len(x), len(y), [r for r in x if r not in y][:3], [r for r in y if r not in x][:3])


def parameters(sql, rnd):
    given = []

    def one(m):
        if rnd.random() < 0.25:
            return m.group(0)
        if m.group(2):
            given.append((m.group(2), m.group(1)))
        elif m.group(3):
            given.append(("numeric", m.group(3)))
        elif m.group(4):
            given.append(("varchar", m.group(4)))
        elif m.group(5):
            given.append((m.group(5), m.group(6)))
        else:
            given.append(("float8", m.group(7)))
        return "$%d" % len(given)
    return LITERAL.sub(one, sql), given


def ways_of(i, sql, types, rnd):
    names = ",".join("x%d" % (k + 1) for k in range(len(types)))
    w = {
        "WITH, materialized": "WITH c(%s) AS MATERIALIZED (%s) TABLE c" % (names, sql),
        "WITH, not materialized": "WITH c(%s) AS NOT MATERIALIZED (%s) SELECT * FROM c" % (names, sql),
        "a FROM item": "SELECT * FROM (%s) d(%s) OFFSET 0" % (sql, names),
        "a LATERAL item": "SELECT d.* FROM (VALUES (1)) o(z), LATERAL (%s) d(%s)" % (sql, names),
        "a prepared statement": "PREPARE q_%d AS %s; EXECUTE q_%d; EXECUTE q_%d" % (i, sql, i, i),
        "a cursor": "BEGIN; DECLARE c CURSOR FOR %s; FETCH ALL FROM c" % sql,
        "a small work_mem": "SET work_mem = '64kB'; %s" % sql,
    }
    text, given = parameters(sql, rnd)
    if given:
        w["parameters"] = "PREPARE r_%d(%s) AS %s; EXECUTE r_%d(%s)" % (i, ",".join(t for t, _ in given), text, i, ",".join(v for _, v in given))
    if RECORD not in types:
        w["a temporary view"] = "CREATE TEMP VIEW tv_%d(%s) AS %s; TABLE tv_%d" % (i, names, sql, i)
        w["a view"] = "CREATE VIEW v_%d(%s) AS %s; TABLE v_%d" % (i, names, sql, i)
        w["CREATE TABLE AS"] = "CREATE TABLE ct_%d(%s) AS %s; TABLE ct_%d" % (i, names, sql, i)
        w["a materialized view"] = "CREATE MATERIALIZED VIEW mv_%d(%s) AS %s; TABLE mv_%d" % (i, names, sql, i)
    if all(t in TYPES for t in types):
        cols = ",".join("o%d %s" % (k, TYPES[t]) for k, t in enumerate(types))
        w["an SQL function"] = ("CREATE FUNCTION f_%d() RETURNS TABLE(%s) LANGUAGE sql STABLE AS $f$ %s $f$; SELECT * FROM f_%d()" % (i, cols, sql, i))
        w["a PL/pgSQL function"] = ("CREATE FUNCTION g_%d() RETURNS TABLE(%s) LANGUAGE plpgsql AS $f$ BEGIN RETURN QUERY %s; END $f$; "
                                    "SELECT * FROM g_%d()" % (i, cols, sql, i))
    return w


UNORDERED = {"a LATERAL item", "a materialized view", "a view", "a temporary view", "CREATE TABLE AS"}
# A parameter is not a constant: its place in GROUP BY, its type.
OF_PARAMETERS = {"42803", "42804", "42P18"}


class Check:
    def __init__(self, show):
        self.show, self.n, self.shown = show, collections.Counter(), collections.Counter()

    def found(self, way, seed, i, sql, what):
        self.n["different"] += 1
        self.shown[way] += 1
        if self.shown[way] <= self.show:
            print("=== seed %d, query %d, %s: %s\n%s\n" % (seed, i, way, what, sql), flush=True)

    def seed(self, s, seed, queries, deep):
        rnd = random.Random(seed * 7)
        g = (deepgen if deep else sqldiff).Gen(seed)
        for x in g.setup():
            s.must(x)
        for t, cols in g.schema.tables:
            for c, _ in cols:
                if rnd.random() < 0.25:
                    s.must("CREATE INDEX ON %s(%s)" % (t, c))
        kept = []
        for i in range(queries):
            sql, ordered, _ = g.query()
            sql = sql.replace("--", "- -")
            any_scale = bool(sqldiff.DEDUP.search(sql))
            base = s.run(sql)
            self.n["queries"] += 1
            if base[0] or base[2] is None:
                self.n["errors"] += 1
                continue
            stored = False
            for way, text in ways_of(i, sql, base[2], rnd).items():
                r = s.run(text)
                if way == "a cursor" or r[0]:
                    s.run("ROLLBACK")
                if way == "a small work_mem":
                    s.must("RESET work_mem")
                stored = stored or way == "a view" and not r[0]
                if way == "parameters" and r[0] and r[0][0] in OF_PARAMETERS:
                    continue
                self.n["ways"] += 1
                what = differs(base, r, ordered and way not in UNORDERED, any_scale)
                if what:
                    self.found(way, seed, i, text, what)
            if stored:
                text = s.run("SELECT pg_get_viewdef('v_%d'::regclass)" % i)
                if not text[0]:   # what it does not print is 0A000
                    self.n["ways"] += 1
                    what = differs(base, s.run(text[1][0]), False, any_scale)
                    if what:
                        self.found("a view's text", seed, i, text[1][0] + "\n-- of " + sql, what)
            if not ordered and RECORD not in base[2] and len(kept) < 12:
                e = s.run("CREATE MATERIALIZED VIEW iv_%d(%s) WITH (incremental = true) AS %s" %
                          (i, ",".join("x%d" % k for k in range(len(base[2]))), sql))[0]
                if not e:
                    kept.append((i, sql))
                elif e[0] != "0A000" and not e[0].startswith("22"):
                    self.found("an incremental view", seed, i, sql, "%s %s" % e)
        self.n["incremental views"] += len(kept)
        for _ in range(4):
            t, cols = rnd.choice(g.schema.tables)
            c, ty = rnd.choice(cols[1:])
            change = rnd.choice(["UPDATE %s SET %s = %s WHERE k %% 3 = %d" % (t, c, g.literal(ty), rnd.randrange(3)),
                                 "DELETE FROM %s WHERE k %% 4 = %d" % (t, rnd.randrange(4)),
                                 "INSERT INTO %s SELECT k + 100, %s FROM %s WHERE k < 6" % (t, ", ".join(c for c, _ in cols[1:]), t)])
            if s.run(change)[0]:
                continue
            for i, sql in kept:
                self.n["looks at them"] += 1
                what = differs(s.run(sql), s.run("TABLE iv_%d" % i), False, True)
                if what:
                    self.found("an incremental view", seed, i, sql + "\n-- after " + change, what)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--msqld", required=True)
    ap.add_argument("--seeds", default="1:5")
    ap.add_argument("--queries", type=int, default=50)
    ap.add_argument("--store", default="memory")
    ap.add_argument("--deep", action="store_true", help="deepgen.py's queries")
    ap.add_argument("--show", type=int, default=2)
    a = ap.parse_args()
    lo, hi = (int(x) for x in a.seeds.split(":"))
    work = tempfile.mkdtemp(prefix="waysdiff", dir=os.environ.get("TMPDIR", "/tmp"))
    ns = library(a.msqld, work)
    check = Check(a.show)
    server = ns["Server"]("--data", os.path.join(work, "data"), "--store", a.store, "--threads", "1")
    try:
        for seed in range(lo, hi + 1):
            Session(ns, server.port, "postgres").must("CREATE DATABASE w%d" % seed)
            s = Session(ns, server.port, "w%d" % seed)
            check.seed(s, seed, a.queries, a.deep)
            s.c.terminate()
            Session(ns, server.port, "postgres").must("DROP DATABASE w%d" % seed)
        server.stop()
    finally:
        server.p.kill()
        shutil.rmtree(work, ignore_errors=True)
    print("seeds %s: %s" % (a.seeds, ", ".join("%d %s" % (n, what) for what, n in sorted(check.n.items()))))
    return 1 if check.n["different"] or ns["failures"] else 0


if __name__ == "__main__":
    sys.exit(main())
