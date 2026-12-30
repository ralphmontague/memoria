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

# The names of databases' files (docs/msqld-databases-design.md). A name that was changed and whose directory was not flushed may be the old one after a
# power cut. So the answer to CREATE, ALTER and DROP DATABASE comes when every changed directory was flushed, and a second name of one statement is
# changed after the first one was. And msqld killed after each of these changes: the statement is done as a whole or not at all, and no actor is lost.
#
#   names_test.py MSQLD SHIM WORKDIR

import os
import shutil
import signal
import subprocess
import sys
import traceback

MSQLD, SHIM, WORK = sys.argv[1:4]

_src = open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "msqld_test.py")).read()
_ns = {"__name__": "msqld_names_client"}
_argv = sys.argv
sys.argv = [_argv[0], MSQLD, WORK]
exec(compile(_src[:_src.rindex("\nmain()")], "msqld_test.py", "exec"), _ns)
sys.argv = _argv
Client, rows_of, check, failures = _ns["Client"], _ns["rows_of"], _ns["check"], _ns["failures"]

shutil.rmtree(WORK, ignore_errors=True)
os.makedirs(WORK)
started = []


class Server:
    def __init__(self, data, kill=None):
        self.data, self.log = data, data + ".log"
        env = dict(os.environ, LD_PRELOAD=SHIM, NAMES_LOG=self.log)
        if kill:
            env["NAMES_KILL"] = kill
        self.p = subprocess.Popen([MSQLD, "--superuser-for-unknown", "--listen", "127.0.0.1:0", "--threads", "2", "--actor-shards", "1", "--data", data],
                                  stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, env=env)
        started.append(self.p)
        line = self.p.stdout.readline()
        if "listening on" not in line:
            raise RuntimeError("msqld does not start: " + self.p.stderr.read())
        self.port = int(line.split("127.0.0.1:")[1].split(",")[0])

    def client(self, db="postgres"):
        return Client(self.port, user="postgres", params={"database": db})

    def stop(self):
        self.p.send_signal(signal.SIGTERM)
        check(self.p.wait(timeout=60) == 0, "msqld stops: " + self.p.stderr.read())

    def names(self):
        with open(self.log) as f:
            return [line.split() for line in f.read().splitlines()]


def q(c, sql):
    res, err = c.query(sql)
    check(err is None, "%s: %s" % (sql[:200], err and err.fields))
    return rows_of(res) if err is None else []


def changed(line):
    """The directories in which a line of the log changed a name. A database's actors that are gone may come back: they are removed at the start."""
    if line[0] == "flush":
        return set()
    return {os.path.dirname(p) for p in line[1:] if "%gone" not in p}


def flushed(server, first, what):
    """All names changed since the line `first` were flushed, and each of the data directory's before the next one."""
    log = server.names()[first:]
    dirty = {}
    for line in log:
        if line[0] == "flush":
            dirty.pop(line[1], None)
            continue
        for d in changed(line):
            check(d != server.data or d not in dirty, "%s: %s before a flush of the change before it, %s" % (what, line, dirty.get(d)))
            dirty[d] = line
    check(not dirty, "%s: done, and not flushed: %s" % (what, dirty))
    return log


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


def fill(c):
    """An actor with 5 in it, and a row."""
    q(c, "create table t (n int)")
    q(c, "insert into t values (1)")
    q(c, MODULE)
    actor = q(c, "select m.box_new()")[0][0]
    q(c, "call m.add('%s', 5)" % actor)
    return actor


def names_are_flushed():
    data = os.path.join(WORK, "flushed")
    s = Server(data)
    flushed(s, 0, "the start")
    c = s.client()
    at = len(s.names())
    def step(sql, wanted, on=c):
        nonlocal at
        q(on, sql)
        log = flushed(s, at, sql)
        check(any(line[0] == wanted for line in log), "%s: the shim saw no %s: %s" % (sql, wanted, log))
        at = len(s.names())
    step("create database a", "rename")
    a = s.client("a")
    fill(a)
    flushed(s, at, "the first actor")
    at = len(s.names())
    a.terminate()
    step("alter database a rename to b", "rename")
    step("create database c template b", "rename")
    step("drop database b", "remove")
    step("drop database c", "remove")
    s.stop()


def killed(name, sql, at, dbs):
    """msqld is killed after the change `at` of `sql`. `dbs`: one of these has the row and the actor then, and no other database is there."""
    data = os.path.join(WORK, name)
    s = Server(data)
    c = s.client()
    q(c, "create database a")
    a = s.client("a")
    actor = fill(a)
    a.terminate()
    s.stop()
    s = Server(data, at.replace("DATA", data))
    try:
        s.client().query(sql)
        check(False, "%s: %s was not killed at %s: %s" % (name, sql, at, s.names()))
    except (EOFError, OSError):
        pass
    check(s.p.wait(timeout=20) == -signal.SIGKILL, "%s: killed" % name)
    for again in range(2):
        s = Server(data)
        c = s.client()
        there = {r[0] for r in q(c, "select datname from pg_database where not datistemplate and datname <> 'postgres'")}
        check(there in [{d} if d else set() for d in dbs], "%s: the databases %s, not one of %s" % (name, there, dbs))
        left = {f for f in os.listdir(data) if "%" in f or f.endswith(".new")}
        check(not left, "%s: left behind: %s" % (name, left))
        for d in there:
            x = s.client(d)
            check(q(x, "select n from t") == [["1"]], "%s: the row in %s" % (name, d))
            q(x, "call m.add('%s', 1)" % actor)
            total = q(x, "select n from m.box_total")
            check(total == [["%d" % (6 + again)]], "%s: the actor in %s: %s" % (name, d, total))
            x.terminate()
        s.stop()
    if not there:
        check(not [f for f in os.listdir(data) if f.startswith("a.")], "%s: nothing of a is left: %s" % (name, os.listdir(data)))


RENAME, DROP = "alter database a rename to b", "drop database a"
def disk_is_full():
    """CREATE DATABASE says so, in PostgreSQL's words for programs, and leaves nothing behind."""
    data = os.path.join(WORK, "full")
    s = Server(data)
    c = s.client()
    q(c, "create table t (n int)")
    for template in ("", " template postgres"):
        open(s.log + ".full", "w").close()
        _, err = c.query("create database d" + template)
        check(err and err.fields.get("C") == "53100", "a database on a full disk%s: %s" % (template, err and err.fields))
        check(not [n for n in os.listdir(data) if n.startswith("d.")], "nothing is left of it: %s" % os.listdir(data))
        check(q(c, "select count(*) from t")[0][0] == "0", "the server goes on")
        os.remove(s.log + ".full")
        q(c, "create database d" + template)
        q(c, "drop database d")
    c.terminate()
    s.stop()


def keep(s, end):
    """Names with this end cannot be removed or given; none: all can."""
    with open(s.log + ".new", "w") as f:
        f.write(end)
    os.rename(s.log + ".new", s.log + ".kept")


def actors_stay():
    """The directory of a dropped database's actors that could not be removed is not the next database's of the name;
    one that got no name by a RENAME is found again, and no actors are made beside it."""
    s = Server(os.path.join(WORK, "actors"))
    c = s.client()
    q(c, "create database d")
    d = s.client("d")
    fill(d)
    d.terminate()
    keep(s, "/key")
    q(c, "drop database d")
    _, err = c.query("create database d")
    check(err and err.fields.get("C") == "58030", "beside the actors of another: %s" % (err and err.fields))
    _, err = c.query("create database d")
    check(err and err.fields.get("C") == "58030", "and again: %s" % (err and err.fields))
    keep(s, "")
    q(c, "create database d")
    d = s.client("d")
    q(d, MODULE)
    check(q(d, "select n from m.box_total") == [], "a new database has no actors")
    actor = q(d, "select m.box_new()")[0][0]
    q(d, "call m.add('%s', 5)" % actor)
    d.terminate()
    keep(s, "/e.actors")
    q(c, "alter database d rename to e")
    e = s.client("e")
    for sql in ("call m.add('%s', 1)" % actor, "select m.box_new()"):
        _, err = e.query(sql)
        check(err and err.fields.get("C") == "58030", "%s, between two names: %s" % (sql, err and err.fields))
    keep(s, "")
    q(e, "call m.add('%s', 1)" % actor)
    check(q(e, "select n from m.box_total") == [["6"]], "the actor of the renamed one")
    e.terminate()
    q(c, "drop database e")
    left = [f for f in os.listdir(s.data) if "actors" in f]
    check(not left, "nothing is left: %s" % left)
    c.terminate()
    s.stop()


def file_stays():
    """A DROP DATABASE that can't remove the file is an error, and the database is there with its owner, its rows and its actor."""
    s = Server(os.path.join(WORK, "stays"))
    c = s.client()
    q(c, "create role her")
    q(c, "create database d owner her")
    d = s.client("d")
    actor = fill(d)
    d.terminate()
    keep(s, ".mdb")
    _, err = c.query("drop database d")
    check(err and err.fields.get("C") == "58030", "a file that stays: %s" % (err and err.fields))
    d = s.client("d")
    q(d, "call m.add('%s', 1)" % actor)
    there = q(d, "select (select count(*) from t), n from m.box_total")
    check(there == [["1", "6"]], "all is there: %s" % there)
    check(q(c, "select pg_get_userbyid(datdba) from pg_database where datname = 'd'") == [["her"]], "its owner is")
    d.terminate()
    os.remove(s.log + ".kept")
    q(c, "drop database d")
    q(c, "drop role her")
    c.terminate()
    s.stop()


CASES = [
    ("rename_1", RENAME, "rename DATA/a.actors ", ["a"]),
    ("rename_2", RENAME, "rename DATA/a.mdb ", ["b"]),
    ("rename_3", RENAME, "rename DATA/a%to%b.actors ", ["b"]),
    ("drop_1", DROP, "rename DATA/a.actors ", ["a"]),
    ("drop_2", DROP, "remove DATA/a.mdb", [None]),
    ("drop_3", DROP, "remove DATA/a%gone.actors/", [None]),
]


def main():
    try:
        names_are_flushed()
        disk_is_full()
        file_stays()
        actors_stay()
        for case in CASES:
            killed(*case)
    except Exception:
        traceback.print_exc()
        failures.append("an exception")
    finally:
        for p in started:
            if p.poll() is None:
                p.kill()
                p.wait()
    if failures:
        print("%d failures" % len(failures))
        sys.exit(1)
    print("msqld names: ok")


main()
