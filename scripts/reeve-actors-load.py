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
# What actors in msqld cost a client (docs/reeve-actors-design.md, 10): pgbench calls, sends to and asks actors
# of a module, and commits a row for comparison. Then new versions of a module come to 10,000 actors.
#
#   reeve-actors-load.py BUILD DIR [SECONDS]
#
# BUILD: a build directory with msqld (build/release); DIR: where the databases go, on the disk to measure.

import os
import shutil
import subprocess
import sys
import time

BUILD, DIR = sys.argv[1], sys.argv[2]
SECONDS = sys.argv[3] if len(sys.argv) > 3 else "4"
ACTORS = 64
WORK = os.path.join(DIR, "reeve-actors-load")
BIN = "/usr/lib/postgresql/19/bin/" if os.path.exists("/usr/lib/postgresql/19/bin/pgbench") else ""

MODULE = """create module m as $reeve$module m;
pub actor count {
    pub event add(n: int);
    pub event put(n: int);
    pub state total(n: int);
    on new() { sql insert into total values (0); }
    on add(n) { sql update total set n = n + $n; reply(value(sql select n from total)); }
    on put(n) { sql update total set n = n + $n; }
    pub fn now() -> int { return value(sql select n from total); }
}
pub task add(c: actor, n: int) -> int { return call c.add(n); }
$reeve$"""

def version(v, n, renamed):
    """Of a module whose actors have ten rows each: in a state of the same name, or of another one, which `on upgrade` fills."""
    now, was = ("s%d" % (n % 2), "s%d" % ((n + 1) % 2)) if renamed else ("s", "s_before")
    return """create or replace module as $reeve$module %s;
pub actor box {
    pub state %s(id: int, n: int);
    on new() { for i in 0..10 { sql insert into %s values ($i, 1); } }
    on upgrade(%s) { for r in %s { sql insert into %s values (${r.id}, ${r.n}); } }
    pub fn version() -> int { return %d; }
}
$reeve$""" % (v, now, now, was, was, now, n)


UPGRADED = 10000

RUNS = [
    ("a row read", "select n from rows where id = 1;", (1, 64)),
    ("a row committed", "insert into rows (n) values (1);", (1, 64)),
    ("call, one handler", "call m.add(:'id', 1);", (1, 64)),
    ("ask", "select m.count_now(:'id');", (1, 64)),
    ("select a state", "select n from m.count_total where actor = :'id';", (1, 64)),
    ("send", "select m.count_put(:'id', 1);", (1, 64)),
    ("a row and a send", "with r as (insert into rows (n) values (1) returning 1) select m.count_put(:'id', 1) from r;", (1, 64)),
    # The last two: nothing holds a sender up, and what comes after them waits for the actors to get through.
    ("the same, async", "with r as (insert into rows (n) values (1) returning 1) select m.count_put(:'id', 1) from r;", (1, 64)),
    ("send, async", "select m.count_put(:'id', 1);", (1, 64)),
]

shutil.rmtree(WORK, ignore_errors=True)
os.makedirs(WORK)
server = subprocess.Popen([os.path.join(BUILD, "dsl-engine/msqld"), "--data", os.path.join(WORK, "data"), "--listen", "127.0.0.1:0", *sys.argv[4:]],
                          stdout=subprocess.PIPE, text=True)
try:
    port = server.stdout.readline().split("127.0.0.1:")[1].split(",")[0]
    env = dict(os.environ, PGHOST="127.0.0.1", PGPORT=port, PGUSER="postgres", PGDATABASE="postgres")

    def psql(sql):
        return subprocess.run([BIN + "psql", "-XAtq", "-v", "ON_ERROR_STOP=1", "-c", sql], env=env, check=True, capture_output=True, text=True).stdout

    psql("create table rows (id bigserial primary key, n int)")
    psql(MODULE)
    ids = psql("select m.count_new() from generate_series(1, %d)" % ACTORS).split()
    script = os.path.join(WORK, "run.sql")
    print("%-20s %8s %12s %10s" % ("", "clients", "a second", "ms each"))
    for what, sql, clients in RUNS:
        # Each client has an actor of its own, and so one text, whose plan the server keeps.
        with open(script, "w") as f:
            if ":'id'" in sql:
                f.write("".join("\\if :client_id = %d\n%s\n\\endif\n" % (k, sql.replace(":'id'", "'%s'" % ids[k])) for k in range(max(clients))))
            else:
                f.write(sql + "\n")
        for n in clients:
            how = dict(env, PGOPTIONS="-c actor_send=async") if "async" in what else env
            out = subprocess.run([BIN + "pgbench", "-n", "-c", str(n), "-j", str(min(n, 8)), "-T", SECONDS, "-f", script], env=how, capture_output=True, text=True)
            tps = [x for x in out.stdout.splitlines() if x.startswith("tps")]
            if not tps or out.returncode:
                print("%-20s %8d  failed: %s" % (what, n, out.stderr.strip()[-300:]))
                continue
            each = [x for x in out.stdout.splitlines() if x.startswith("latency average")][0].split("=")[1].split()[0]
            print("%-20s %8d %12.0f %10s" % (what, n, float(tps[0].split("=")[1].split()[0]), each), flush=True)
    before, at = 0, time.time()
    while True:
        taken = int(psql("select sum(n) from m.count_total"))
        if taken == before:
            break
        before = taken
        time.sleep(0.2)
    print("all taken %.1f s after the last was sent" % (time.time() - at))

    def timed(sql):
        at = time.time()
        psql(sql)
        return time.time() - at

    for renamed in (False, True):
        v = "w" if renamed else "v"
        psql("drop table if exists boxes")
        psql(version(v, 0, renamed))
        psql("create table boxes as select %s.box_new() as a from generate_series(1, %d)" % (v, UPGRADED))
        psql("select count(*) from %s.box_s%s" % (v, "0" if renamed else ""))
        for n in (1, 2, 3):
            commit = timed(version(v, n, renamed))
            walk = timed("select count(*) from %s.box_s%s" % (v, n % 2 if renamed else ""))
            left = psql("select count(*) from boxes where %s.box_version(a) <> %d" % (v, n)).strip()
            print("%s: COMMIT %.0f ms, %d actors after %.2f s more, %s left behind" % (
                "by `on upgrade`" if renamed else "a state that fits", commit * 1000, UPGRADED, walk, left), flush=True)
finally:
    server.terminate()
    server.wait(timeout=60)
    shutil.rmtree(WORK, ignore_errors=True)
