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

# One flush of the disk for each commit, or two (docs/oltp-single-flush-design.md, 4). msqld is killed, and the blocks
# of a store's last commit are damaged: those of a database, of the cluster's system database, of a shard of actors.
# With one flush the server starts at the commit before and says whose store it was and why; it says nothing at the
# start after the next commit. With `--commit-flushes 2` the damage is an error. msql and mdatalog say it too.
#
#   flushes_test.py MSQLD MSQL MDATALOG LAST_POINT LIBMSQL|none WORKDIR

import ctypes
import os
import shutil
import signal
import subprocess
import sys
import threading
import traceback

MSQLD, MSQL, MDATALOG, LAST_POINT, LIBMSQL, WORK = sys.argv[1:7]

_src = open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "msqld_test.py")).read()
_ns = {"__name__": "msqld_flushes_client"}
_argv = sys.argv
sys.argv = [_argv[0], MSQLD, WORK]
exec(compile(_src[:_src.rindex("\nmain()")], "msqld_test.py", "exec"), _ns)
sys.argv = _argv
Client, rows_of, check, failures = _ns["Client"], _ns["rows_of"], _ns["check"], _ns["failures"]

shutil.rmtree(WORK, ignore_errors=True)
os.makedirs(WORK)

# This test says how many flushes there are.
ENV = {k: v for k, v in os.environ.items() if k != "MEMORIA_SWMR_SINGLE_FLUSH"}
TOLD = "the last commit was left when the store was opened"
SHARDS = 2
started = []      # every msqld, so that none outlives a check that failed


class Server:
    def __init__(self, data, *args):
        self.p = subprocess.Popen([MSQLD, "--superuser-for-unknown", "--listen", "127.0.0.1:0", "--threads", "2", "--actor-shards", str(SHARDS),
                                   "--data", data, *args], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, env=ENV)
        started.append(self.p)
        line = self.p.stdout.readline()
        self.port, self.err = 0, ""
        if "listening on" in line:
            self.port = int(line.split("127.0.0.1:")[1].split(",")[0])
        else:
            self.err = self.p.stderr.read()
            self.p.wait(timeout=30)

    def stop(self):
        self.p.send_signal(signal.SIGTERM)
        code = self.p.wait(timeout=60)
        self.err = self.p.stderr.read()
        check(code == 0, "msqld exits 0 at SIGTERM (was %s): %s" % (code, self.err))

    def kill(self):
        self.p.kill()
        self.p.wait()
        self.err = self.p.stderr.read()


def connect(server):
    return Client(server.port, user="postgres", params={"database": "postgres"})


def q(c, sql):
    res, err = c.query(sql)
    check(err is None, "%s: %s" % (sql[:200], err and err.fields))
    return rows_of(res) if err is None else []


def error(c, sql):
    _, err = c.query(sql)
    return err.fields.get("M") if err else None


def last_point(store, *how):
    p = subprocess.run([LAST_POINT, store, *how], capture_output=True, text=True)
    check(p.returncode == 0, "%s %s: %s" % (store, how, p.stderr))
    return p.stdout.split()


MODULE = """create or replace module as $reeve$module m;
pub actor box {
    pub event add(n: int);
    pub state total(n: int);
    on add(n) {
        let t = coalesce(value(sql select n from total), 0) + n;
        sql delete from total;
        sql insert into total values ($t);
        reply(t);
    }
}
pub task add(b: actor, n: int) -> int { return call b.add(n); }
$reeve$"""


def crashed(name, *args):
    """What a server left that was killed when the last commit of each store had been told: three rows, two roles, an actor or more in each shard."""
    data = os.path.join(WORK, name)
    s = Server(data, *args)
    check(s.port, "%s: msqld does not start: %s" % (name, s.err))
    c = connect(s)
    q(c, MODULE)
    actors = []
    while len({a[:8] for a in actors}) < SHARDS:            # the shard is the first part of an identifier
        actors.append(q(c, "select m.box_new()")[0][0])
    for n in (1, 2, 3):
        for a in actors:
            q(c, "call m.add('%s', %d)" % (a, n))
    for r in ("r1", "r2"):
        q(c, "create role " + r)
    q(c, "create table t (n int)")
    for n in (1, 2, 3):
        q(c, "insert into t values (%d)" % n)
    s.kill()
    check(TOLD not in s.err, "%s: a new server left nothing: %s" % (name, s.err))
    return data, actors


def state(c, actors):
    return (q(c, "select count(*) from t")[0][0], [r[0] for r in q(c, "select rolname from pg_roles where rolname in ('r1', 'r2') order by 1")],
            sorted(int(q(c, "select coalesce(sum(n), 0) from m.box_total where actor = '%s'" % a)[0][0]) for a in actors))


def whole(actors):
    return ("3", ["r1", "r2"], [6] * len(actors))


STORES = {"postgres.mdb": "msqld: database postgres: ", "global/catalog.mdb": "msqld: the cluster's system database: ",
          "postgres.actors/shards.data:0": "msqld: the actors of database postgres: shard 0: ",
          "postgres.actors/shards.data:1": "msqld: the actors of database postgres: shard 1: "}


def damaged(data, actors, store, one):
    what = "%s, %s" % ("one flush" if one else "two flushes", store)
    here = "%s-%s" % (data, store.replace("/", "-").replace(":", "-"))
    shutil.copytree(data, here)
    kind = last_point(os.path.join(here, store), "damage")
    check(kind[1:2] == ["unflushed" if one else "flushed"] and int(kind[2]) > 1, "%s: how the last commit was written: %s" % (what, kind))
    s = Server(here)            # with one flush: how the commit was written decides
    if not one:
        # The actors' shards are the only ones that a server does without.
        if s.port:
            check("actors" in store, "%s: the server starts with a damaged store" % what)
            c = connect(s)
            e = error(c, "select count(*) from m.box_total")
            check(e and "cannot be opened" in e, "%s: the actors are asked for: %s" % (what, e))
            c.terminate()
            s.stop()
        check(TOLD not in s.err and s.err, "%s: an error, and nothing was left: %s" % (what, s.err))
        return
    check(s.port, "%s: msqld does not start: %s" % (what, s.err))
    if not s.port:
        return
    c = connect(s)
    rows, roles, totals = state(c, actors)
    if store == "postgres.mdb":
        check((rows, roles, totals) == ("2", *whole(actors)[1:]), "%s: the last row is gone: %s" % (what, (rows, roles, totals)))
    elif store == "global/catalog.mdb":
        check(rows == "3" and roles != ["r1", "r2"] and totals == [6] * len(actors), "%s: the last role is gone: %s" % (what, (rows, roles, totals)))
    else:
        check(rows == "3" and roles == ["r1", "r2"] and totals != [6] * len(actors), "%s: an actor's last message is gone: %s" % (what, (rows, roles, totals)))
    # The next commit of each store.
    q(c, "insert into t values (4)")
    q(c, "create role r3")
    for a in actors:
        q(c, "call m.add('%s', 1)" % a)
    c.terminate()
    s.stop()
    lines = [x for x in s.err.splitlines() if TOLD in x]
    check(len(lines) == 1 and lines[0].startswith(STORES[store]) and "is not whole" in lines[0], "%s: what the server says: %s" % (what, s.err))
    s = Server(here)
    s.stop()
    check(TOLD not in s.err, "%s: it is said until the next commit: %s" % (what, s.err))
    shutil.rmtree(here, ignore_errors=True)


def commits(one):
    data, actors = crashed("one" if one else "two", *([] if one else ["--commit-flushes", "2"]))
    same = data + "-whole"
    shutil.copytree(data, same)
    s = Server(same)
    c = connect(s)
    check(state(c, actors) == whole(actors), "%s: a killed server's commits: %s" % (same, state(c, actors)))
    c.terminate()
    s.stop()
    check(TOLD not in s.err, "%s: nothing was left: %s" % (same, s.err))
    side_by_side([lambda store=store: damaged(data, actors, store, one) for store in STORES])


def options():
    for n in ("0", "3"):
        p = subprocess.run([MSQLD, "--commit-flushes", n], capture_output=True, text=True, timeout=30)
        check(p.returncode == 2 and "--commit-flushes %s: 1 or 2" % n in p.stderr, "--commit-flushes %s: %s %s" % (n, p.returncode, p.stderr))


def tools():
    # A header that is damaged is told of however the commit was written; these close their stores.
    told = "left its last commit"
    db = os.path.join(WORK, "tool.mdb")
    s = lambda text: subprocess.run([MSQL, db, "-c", text], capture_output=True, text=True, timeout=60, env=ENV)
    server = subprocess.Popen([MSQLD, "--listen", "127.0.0.1:0", "--db", db], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, env=ENV)
    started.append(server)
    server.stdout.readline()
    server.send_signal(signal.SIGTERM)
    server.communicate(timeout=60)
    p = s("create table t (n int)")
    check(p.returncode == 0 and told not in p.stderr, "msql: %s" % p.stderr)
    last_point(db, "header")
    p = s("select 1")
    check(p.returncode == 0 and "msql: the open of %s %s" % (db, told) in p.stderr, "msql says it: %s" % p.stderr)
    if LIBMSQL != "none":
        lib = ctypes.CDLL(LIBMSQL)
        lib.msql_dropped_point.restype = ctypes.c_char_p
        lib.msql_dropped_point.argtypes = lib.msql_close.argtypes = [ctypes.c_void_p]
        lib.msql_exec.argtypes = [ctypes.c_void_p, ctypes.c_char_p]
        for text, says in ((b"insert into t values (1)", True), (b"select 1", False)):
            h = ctypes.c_void_p()
            rc = lib.msql_open(db.encode(), ctypes.byref(h))
            why = lib.msql_dropped_point(h)
            check(rc == 0 and (b"the last consistency point may be gone" in why) == says and (says or why == b""), "libmsql says it %s: %s %s" % (says, rc, why))
            check(lib.msql_exec(h, text) == 0, "libmsql: %s" % text)
            lib.msql_close(h)

    machine = os.path.join(WORK, "machine.mdb")
    copy = os.path.join(WORK, "machine-mcp.mdb")
    program = os.path.join(WORK, "p.dl")
    open(program, "w").write(".decl e(n: number)\n.input e\n.decl r(n: number)\nr(n) :- e(n).\n")
    def steps(mcp=False, machine=machine):
        how = ["--mcp"] if mcp else ["--steps", "-"]
        return subprocess.run([MDATALOG, *([] if mcp else [program]), *how, "--store", machine], input="", capture_output=True, text=True, timeout=60, env=ENV)
    p = steps()
    check(p.returncode == 0 and told not in p.stderr, "mdatalog: %s %s" % (p.stdout, p.stderr))
    last_point(machine, "header")
    shutil.copyfile(machine, copy)
    for mcp, file in ((False, machine), (True, copy)):
        p = steps(mcp, file)
        check("mdatalog: the open of %s %s" % (file, told) in p.stderr, "mdatalog%s says it: %s" % (" --mcp" if mcp else "", p.stderr))


def side_by_side(fns):
    def run(fn):
        try:
            fn()
        except Exception:
            check(False, traceback.format_exc())
    threads = [threading.Thread(target=run, args=(fn,)) for fn in fns]
    for t in threads:
        t.start()
    for t in threads:
        t.join()


side_by_side([lambda: commits(True), lambda: commits(False), options, tools])
for p in started:
    if p.poll() is None:
        p.kill()
        p.wait()
if failures:
    sys.stderr.write("%d failure(s)\n" % len(failures))
    sys.exit(1)
shutil.rmtree(WORK, ignore_errors=True)
print("ok")
