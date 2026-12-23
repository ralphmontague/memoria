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

# The printed definitions against PostgreSQL's (docs/sql-stored-queries-design.md, Q7):
# each FILE runs through msql (a database in memory) and through a PostgreSQL cluster
# (a database of its own); then each side prints its definitions: a view's and a
# materialized view's query (pg_views, pg_matviews; and pg_get_viewdef(oid, true), PRETTYFLAG_PAREN,
# units "pretty"), an SQL-standard body
# (pg_get_function_sqlbody), a policy's expressions (pg_policies). A unit is one object,
# by its kind and name; it is equal when both sides print one text.
#
#   viewdiff.py --msql PATH [--pgbin DIR] [--psql PATH] [--host DIR --port N]
#               [--expect DIR] [--show N] FILE...
#
# --host/--port: a running cluster (development); else one is made with --pgbin's initdb.
# --expect DIR: DIR/<file's name>.diffs lists the units known to differ (their names, a
# line each, "#" comments); a unit that differs and is not listed, or is listed and is now
# equal, fails the run (ctest's mode).

import argparse
import json
import os
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "pgdiff"))
from pgdiff import Postgres, clean_env  # noqa: E402

# What a FILE may leave behind (an open transaction, a role, a search path) undone first;
# the definitions' line is the one that starts with MARK.
MARK = "@@viewdiff@@"
EXTRACT = """
ROLLBACK;
RESET SESSION AUTHORIZATION;
RESET ROLE;
RESET search_path;
SELECT '@@viewdiff@@' || coalesce(json_agg(json_build_array(k, d) ORDER BY k), '[]') FROM (
  SELECT 'view ' || viewname AS k, definition AS d FROM pg_views WHERE schemaname = 'public'
  UNION ALL
  SELECT 'matview ' || matviewname, definition FROM pg_matviews WHERE schemaname = 'public'
  UNION ALL
  SELECT 'pretty ' || viewname, pg_get_viewdef((quote_ident(schemaname) || '.' || quote_ident(viewname))::regclass, true)
    FROM pg_views WHERE schemaname = 'public'
  UNION ALL
  SELECT 'pretty ' || matviewname, pg_get_viewdef((quote_ident(schemaname) || '.' || quote_ident(matviewname))::regclass, true)
    FROM pg_matviews WHERE schemaname = 'public'
  UNION ALL
  SELECT 'policy ' || tablename || '.' || policyname, coalesce(qual, '-') || ' / ' || coalesce(with_check, '-')
    FROM pg_policies WHERE schemaname = 'public'
  UNION ALL
  SELECT 'function ' || p.oid::regprocedure::text, pg_get_function_sqlbody(p.oid)
    FROM pg_proc p WHERE p.pronamespace = 'public'::regnamespace AND pg_get_function_sqlbody(p.oid) IS NOT NULL
) x;
"""


def printed(cmd, env, script):
    r = subprocess.run(cmd, input=script, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, env=env, timeout=600)
    lines = [ln for ln in r.stdout.splitlines() if ln.startswith(MARK)]
    if not lines:
        raise RuntimeError("no definitions printed: %s" % r.stderr[-2000:])
    return {k: d for k, d in json.loads(lines[-1][len(MARK):])}, r.stderr


def read_expected(path):
    known = set()
    if os.path.exists(path):
        for ln in open(path):
            ln = ln.split("#", 1)[0].strip()
            if ln:
                known.add(ln)
    return known


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--msql", required=True)
    ap.add_argument("--psql", default="psql")
    ap.add_argument("--pgbin")
    ap.add_argument("--host")
    ap.add_argument("--port")
    ap.add_argument("--expect")
    ap.add_argument("--show", type=int, default=20)
    ap.add_argument("files", nargs="+")
    a = ap.parse_args()
    tmp = tempfile.mkdtemp(prefix="viewdiff-")
    pg = None
    if a.host:
        host, port = a.host, a.port
    else:
        pg = Postgres(a.pgbin, tmp)
        host, port = pg.sock, pg.port
    failed = False
    try:
        for n, path in enumerate(a.files):
            script = open(path).read() + "\n" + EXTRACT
            db = "viewdiff_%d_%d" % (os.getpid(), n)
            penv = clean_env({"PGHOST": host, "PGPORT": port, "PGUSER": "postgres"})
            subprocess.run([a.psql, "-X", "-q", "-d", "postgres", "-c", "CREATE DATABASE %s" % db], check=True, env=penv)
            name = os.path.basename(path)
            try:
                try:
                    p, _ = printed([a.psql, "-X", "-q", "-A", "-t", "-d", db, "-f", "-"], penv, script)
                finally:
                    subprocess.run([a.psql, "-X", "-q", "-d", "postgres", "-c", "DROP DATABASE %s" % db], env=penv,
                                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
                m, merr = printed([a.msql, "-X", "-q", "-A", "-t", "-f", "-"], clean_env(), script)
            except (RuntimeError, ValueError, subprocess.TimeoutExpired) as e:
                print("%s: not compared: %s" % (name, str(e)[:500]))
                failed = True
                continue
            keys = sorted(set(p) | set(m))
            differ = [k for k in keys if p.get(k) != m.get(k)]
            known = read_expected(os.path.join(a.expect, name + ".diffs")) if a.expect else set()
            new = [k for k in differ if k not in known]
            fixed = sorted(k for k in known if k in keys and k not in differ)
            print("%s: %d units, %d equal, %d differ (%d not listed), %d listed now equal"
                  % (name, len(keys), len(keys) - len(differ), len(differ), len(new), len(fixed)))
            for k in (new if a.expect else differ)[:a.show]:
                print("--- %s\n  PostgreSQL: %s\n  Memoria:    %s" % (k, json.dumps(p.get(k)), json.dumps(m.get(k))))
            for k in fixed:
                print("--- %s: listed, now equal" % k)
            if a.expect and (new or fixed):
                failed = True
    finally:
        if pg:
            pg.stop()
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
