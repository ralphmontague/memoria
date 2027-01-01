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

# SH-a (docs/self-healing-design.md, 4 and 10): databases whose disk fails for a while, under a library that stands for it (disk_shim.cpp). Who wrote notes
# what it was told. SH1: what it was told is committed is there. SH3: when the disk is well, so is the database, without a restart. SH4: in a group nobody
# sends a copy for that (the file is the same one). SH5: sessions of other databases notice nothing, unless it is the system database.
#
#   healing_test.py MSQLD WORKDIR SHIM [alone | swmr | group | files | damage | starts]
#
# swmr: alone, with stores of that kind.

import errno
import mmap
import os
import shutil
import struct
import sys
import threading
import time

MSQLD, WORK, SHIM = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2]), os.path.abspath(sys.argv[3])
KIND = sys.argv[4] if len(sys.argv) > 4 else "alone"

# The servers and the group of copies_test.py.
_ns = {"__name__": "msqld_healing_servers", "__file__": os.path.join(os.path.dirname(os.path.abspath(__file__)), "copies_test.py")}
_argv = sys.argv
sys.argv = [_argv[0], MSQLD, WORK]
_src = open(_ns["__file__"]).read()
exec(compile(_src[:_src.rindex("\nmain()")], "copies_test.py", "exec"), _ns)
sys.argv = _argv
Server, Group, PgError, check, failures = _ns["Server"], _ns["Group"], _ns["PgError"], _ns["check"], _ns["failures"]
connect, q, ask, soon, error_of = _ns["connect"], _ns["q"], _ns["ask"], _ns["soon"], _ns["error_of"]
GONE = (PgError, OSError, EOFError)
WRITE, FLUSH, READ, NAME = range(4)
DIES = 9999
ENDS = "the database is opened again after an error of its disk"


# What disk_shim.cpp does to the files of one server.
class Disk:
    def __init__(self, name):
        self.path = os.path.join(WORK, name + ".disk")
        with open(self.path, "wb") as f:
            f.write(bytes(4096))
        self.file = open(self.path, "r+b")
        self.page = mmap.mmap(self.file.fileno(), 4096)

    def env(self):
        return dict(os.environ, LD_PRELOAD=SHIM, DISK_CTL=self.path, MEMORIA_SWMR_RING="0", TMPDIR=WORK)

    def fails(self, kinds, only, error=errno.EIO):
        self.page[48:304] = only.encode().ljust(256, b"\0")
        for k in kinds:
            self.page[4 * k:4 * k + 4] = struct.pack("i", error)

    def works(self):
        self.page[0:16] = bytes(16)

    def failed(self):
        return sum(struct.unpack("4q", self.page[16:48]))


def start(disk, *args):
    _ns["ENV"] = disk.env()
    s = Server(*args)
    check(s.port, "msqld starts: " + s.said())
    return s


# Inserts one row after another, on whatever server says that it leads, and notes what it was told.
class Writer(threading.Thread):
    def __init__(self, servers, db, table="t", group=False):
        super().__init__(daemon=True)
        self.servers, self.db, self.table, self.group = servers, db, table, group
        self.ends, self.n = False, 0
        self.done, self.unknown, self.refused, self.states, self.details, self.sessions = set(), set(), set(), set(), set(), 0
        self.start()

    def run(self):
        at = 0
        while not self.ends:
            at += 1
            s = self.servers[at % len(self.servers)]
            try:
                c = connect(s, self.db)
            except PgError as e:
                self.states.add(e.fields.get("C") if hasattr(e, "fields") else str(e))
                time.sleep(0.02)
                continue
            except (OSError, EOFError):
                time.sleep(0.02)
                continue
            self.sessions += 1
            try:
                while not self.ends:
                    self.n += 1
                    n = self.n
                    self.unknown.add(n)
                    res, err = c.query("INSERT INTO %s VALUES (%d)" % (self.table, n))
                    if err is None:
                        self.unknown.discard(n)
                        self.done.add(n)
                    else:
                        code = err.fields.get("C")
                        self.states.add(code)
                        self.details.add(err.fields.get("D", ""))
                        if code in ("25006", "40001"):      # it leads no more, and nothing was written
                            self.unknown.discard(n)
                            self.refused.add(n)
                            break
                    time.sleep(0.002)
                c.terminate()
            except GONE:
                pass
            time.sleep(0.01)

    def end(self):
        self.ends = True
        self.join(30)
        check(not self.is_alive(), "the writer of %s ends" % self.db)

    # On a server that follows, a moment later.
    def all_there(self, s):
        rows = lambda: {int(r[0]) for r in ask(s, "SELECT a FROM " + self.table, self.db)}
        soon(lambda: "all rows are there, and not: %s" % sorted(self.done - rows())[:10], lambda: self.done <= rows())

    def verify(self, s, what):
        rows = [int(r[0]) for r in ask(s, "SELECT a FROM " + self.table, self.db)]
        there = set(rows)
        check(len(rows) == len(there), "%s: no row is there twice" % what)
        check(not self.done - there, "%s: what was told as committed is there, and not: %s" % (what, sorted(self.done - there)[:10]))
        check(not there & self.refused, "%s: what was refused is not there: %s" % (what, sorted(there & self.refused)[:10]))
        check(not there - self.done - self.unknown, "%s: rows of nobody: %s" % (what, sorted(there - self.done - self.unknown)[:10]))


# Makes and drops databases from sessions of `db`, which end while their statements wait or run.
class Maker(threading.Thread):
    def __init__(self, servers, db, name):
        super().__init__(daemon=True)
        self.servers, self.db, self.name_, self.ends, self.done, self.states = servers, db, name, False, 0, set()
        self.start()

    def run(self):
        at = 0
        while not self.ends:
            at += 1
            try:
                c = connect(self.servers[at % len(self.servers)], self.db)
                while not self.ends:
                    for sql in ("CREATE DATABASE " + self.name_, "DROP DATABASE " + self.name_):
                        e = error_of(c, sql)
                        self.done += not e
                        self.states.add(e.get("C"))
                        if e.get("C") in ("25006", "40001"):
                            raise EOFError
                c.terminate()
            except GONE:
                time.sleep(0.02)

    def end(self):
        self.ends = True
        self.join(30)
        check(not self.is_alive(), "who makes databases ends")
        check(self.done > 2, "databases were made and dropped: %d, %s" % (self.done, self.states))
        check(self.states <= {None, "25006", "40001", "40003", "42P04", "3D000", "57P01", "57P03", "58030", "55006", "42704"}, "what who makes databases was told: %s" % self.states)


def health(s, db=None, through="postgres"):
    where = "datname IS NULL" if db is None else "datname = '%s'" % db
    r = ask(s, "SELECT state, healed, tries, why, since IS NOT NULL, next_try IS NOT NULL, healed_at IS NOT NULL FROM msql_health WHERE " + where, through)
    return r[0] if r else None


def healed(s, times, db=None, through="postgres"):
    return soon(lambda: "%s is healed %d times: %s" % (db, times, health(s, db, through)), lambda: (lambda h: h and h[0] == "well" and int(h[1]) == times and h)(health(s, db, through)))


def told_end(c, what):
    e = {}
    try:
        while True:
            t, b = c.recv()
            if t == b"E":
                e = c.fields(b)
    except (OSError, EOFError):
        pass
    check(e.get("C") == "57P01" and ENDS in e.get("M", ""), "%s is told why it ends: %s" % (what, e))


def alone():
    disk = Disk("alone")
    data = os.path.join(WORK, "alone")
    shutil.rmtree(data, ignore_errors=True)
    kind_of = ["--store", "swmr"] if KIND == "swmr" else []
    s = start(disk, "--data", data, *kind_of)
    for sql in ("CREATE DATABASE app", "CREATE DATABASE other"):
        ask(s, sql)
    for db in ("app", "other"):
        ask(s, "CREATE TABLE t (a int)", db)

    # A write fails, then a flush.
    for times, kind in enumerate((WRITE, FLUSH), 1):
        ask(s, "TRUNCATE t", "app")
        ask(s, "TRUNCATE t", "other")
        idle, calm = connect(s, "app"), connect(s, "other")
        q(idle, "SELECT 1")
        app, other, maker = Writer([s], "app"), Writer([s], "other"), Maker([s], "app", "made")
        soon("rows of both", lambda: len(app.done) > 20 and len(other.done) > 20)
        disk.fails([kind], "app.mdb")
        soon("the error is told", lambda: "58030" in app.states)
        h = soon("msql_health says so", lambda: (lambda h: h and h[0] == "sick" and int(h[2]) >= 1 and h)(health(s, "app")))
        check(h[3] and h[4] == "t" and h[5] == "t", "why, since and when it is tried again: %s" % h)
        q(idle, "SELECT count(*) FROM t")       # the disk is asked before anybody is disturbed
        n = len(other.done)
        soon("the other database goes on", lambda: len(other.done) > n + 20)
        check(s.said().count("database app takes no writers") == times, "the log says it once: " + s.said())
        time.sleep(1.5)
        check(health(s, "app")[0] == "sick", "still sick while the disk is bad")
        disk.works()
        healed(s, times, "app")
        told_end(idle, "an idle session of app")
        n = len(app.done)
        soon("app is written again", lambda: len(app.done) > n + 20)
        maker.end()
        app.end()
        other.end()
        app.verify(s, "app after an error of a %s" % ("write" if kind == WRITE else "flush"))
        other.verify(s, "other")
        check(other.sessions == 1 and not other.states, "nobody disturbed the other database: %d sessions, %s" % (other.sessions, other.states))
        q(calm, "SELECT count(*) FROM t")
        calm.terminate()
        check(any("may be there" in d for d in app.details), "a COMMIT that was not made durable says what that means: %s" % app.details)
        check(app.states <= {"58030", "57P01", "57P03"}, "what the writers of app were told: %s" % app.states)
    check("was opened again" in s.said(), "the log says when it is over: " + s.said())

    # A full disk is no sickness.
    full = connect(s, "app")
    disk.fails([WRITE], "app.mdb", errno.ENOSPC)
    res, err = full.query("INSERT INTO t SELECT i FROM generate_series(1000000, 1300000) i")
    state, took = err.fields.get("C") if err else None, health(s, "app")[0]
    disk.works()
    check(state in ("53100", "58030"), "a full disk: %s" % state)
    if took == "well" and state == "53100":
        soon("there is room again", lambda: not error_of(full, "INSERT INTO t VALUES (-1)"))

    # The system database: every session ends, and roles go on.
    before = int(health(s, None)[1])
    calm = connect(s, "other")
    q(calm, "SELECT 1")
    c = connect(s)
    made = []
    disk.fails([FLUSH], "catalog.mdb")
    for i in range(3):
        if not error_of(c, "CREATE ROLE r%d" % i):
            made.append("r%d" % i)
    check(not made, "no role is made on a bad disk: %s" % made)
    soon("the system database is sick", lambda: health(s, None)[0] == "sick")
    q(calm, "SELECT count(*) FROM t")
    disk.works()
    healed(s, before + 1)
    told_end(calm, "a session of another database")
    ask(s, "CREATE ROLE later")
    check(ask(s, "SELECT count(*) FROM pg_roles WHERE rolname = 'later'", "other") == [["1"]], "the databases read the roles again")
    check(all(health(s, d)[0] == "well" for d in ("app", "other", "postgres")), "all are well after it")

    # The file is gone when it is to be opened: it is not made anew, and the database comes back with its file.
    rows = ask(s, "SELECT count(*), sum(a) FROM t", "app")
    was = int(health(s, "app")[1])
    c = connect(s, "app")
    disk.fails([WRITE], "app.mdb")
    check(error_of(c, "INSERT INTO t VALUES (-5)").get("C") in ("58030", "53100"), "it is sick")
    soon("app is sick", lambda: health(s, "app")[0] == "sick")
    path = os.path.join(data, "app.mdb")
    os.rename(path, path + ".away")
    disk.works()
    soon("it is closed", lambda: "can't be opened again" in s.said())
    e = None
    try:
        connect(s, "app")
    except PgError as x:
        e = str(getattr(x, "fields", x))
    check(e and "57P03" in e and "error of its disk" in e, "a login meanwhile: %s" % e)
    c = connect(s)
    for sql in ("DROP DATABASE app", "ALTER DATABASE app RENAME TO b", "CREATE DATABASE app", "CREATE DATABASE b TEMPLATE app"):
        e = error_of(c, sql)
        check(e.get("C") == "58030" and "can't be opened after an error of its disk" in e.get("M", ""), "%s: %s" % (sql, e))
    check(not os.path.exists(path), "no new file in its place")
    os.rename(path + ".away", path)
    healed(s, was + 1, "app")
    now = ask(s, "SELECT count(*), sum(a) FROM t WHERE a <> -5", "app")
    check(now == rows, "all rows are there: %s, were %s" % (now, rows))

    # A stop while it is sick.
    c = connect(s, "app")
    disk.fails([WRITE], "app.mdb")
    error_of(c, "INSERT INTO t VALUES (-6)")
    soon("app is sick again", lambda: health(s, "app")[0] == "sick")
    s.stop()
    disk.works()
    s = start(disk, "--data", data, *kind_of)
    check(ask(s, "SELECT count(*) FROM t WHERE a NOT IN (-5, -6)", "app") == [rows[0][:1]], "the next start has all rows")
    s.stop()

    # A server of one file.
    path = os.path.join(WORK, "single.mdb")
    if os.path.exists(path):
        os.remove(path)
    s = start(disk, "--db", path, *kind_of)
    ask(s, "CREATE TABLE t (a int)")
    w = Writer([s], "postgres")
    soon("rows", lambda: len(w.done) > 20)
    disk.fails([FLUSH], "single.mdb")
    soon("the error is told", lambda: "58030" in w.states)
    time.sleep(1)
    disk.works()
    n = len(w.done)
    soon("it is written again", lambda: len(w.done) > n + 20)
    w.end()
    w.verify(s, "a server of one file")
    r = ask(s, "SELECT state, healed FROM msql_health")
    check(r == [["well", "1"]], "its msql_health: %s" % r)
    s.stop()


def group():
    disks = {n: Disk("disk%d" % n) for n in (1, 2, 3)}
    g = Group("g", databases=("app", "other"))

    def start_all():
        for n in (1, 2, 3):
            _ns["ENV"] = disks[n].env()
            g.start(n)
    start_all()
    lead = g.leader("app")
    for db in ("app", "other"):
        ask(g.servers[lead], "CREATE TABLE t (a int)", db)
    g.whole()

    def file(n, name):
        return os.stat(os.path.join(g.dirs[n], "global" if name == "catalog.mdb" else "", name)).st_ino

    def sane(w, what):
        for n, s in g.live().items():
            w.all_there(s)
            w.verify(s, "%s, server %d" % (what, n))

    # Who leads and who follows, a database and the system database. Nobody is asked for a copy.
    times = {}
    for who, name, kind in (("leads", "app.mdb", WRITE), ("follows", "app.mdb", FLUSH), ("leads", "catalog.mdb", FLUSH), ("follows", "catalog.mdb", WRITE)):
        what = "a server that %s, %s, %s" % (who, name, "writes" if kind == WRITE else "flushes")
        db = "app" if name == "app.mdb" else None
        ask(g.servers[g.leader("app")], "TRUNCATE t", "app")
        w = Writer(list(g.servers.values()), "app", group=True)
        maker = Maker(list(g.servers.values()), "app", "made")
        soon("rows", lambda: len(w.done) > 20)
        n = g.leader("app")
        if who == "follows":
            n = [m for m in (1, 2, 3) if m != n][0]
        s, disk = g.servers[n], disks[n]
        ino, said = file(n, name), len(s.said())
        disk.fails([kind], name)
        if db is None:
            # Something for the roles to write.
            def role():
                c = connect(g.servers[g.leader("postgres")])
                e = error_of(c, "CREATE ROLE x%d" % int(time.time() * 1000))
                c.terminate()
                return not e or True
            threading.Thread(target=lambda: soon("a role", role), daemon=True).start()
        soon(lambda: "%s: its disk fails: %s" % (what, s.said()[said:]), lambda: "takes no writers, and is opened again" in s.said()[said:])
        rows = len(w.done)
        soon("%s: the others go on" % what, lambda: len(w.done) > rows + 20)
        time.sleep(1.5)
        disk.works()
        times[n, db] = times.get((n, db), 0) + 1
        healed(s, times[n, db], db)
        rows = len(w.done)
        soon("%s: written again" % what, lambda: len(w.done) > rows + 20)
        maker.end()
        g.whole()
        w.end()
        sane(w, what)
        check(file(n, name) == ino, "%s: its own file goes on, no copy came: %s" % (what, s.said()[said:]))
        check("gets the database from another" not in s.said()[said:] and "is asked of the server" not in s.said()[said:], "%s: nobody was asked: %s" % (what, s.said()[said:]))

    # Damaged while it was sick: another server gives it.
    n = [m for m in (1, 2, 3) if m != g.leader("app")][0]
    s, disk, ino = g.servers[n], disks[n], file(n, "app.mdb")
    w = Writer(list(g.servers.values()), "other", group=True)
    ask(g.servers[g.leader("app")], "INSERT INTO t VALUES (-1)", "app")
    disk.fails([WRITE], "app.mdb")
    ask(g.servers[g.leader("app")], "INSERT INTO t VALUES (-2)", "app")
    soon("app is sick", lambda: health(s, "app")[0] == "sick")
    with open(os.path.join(g.dirs[n], "app.mdb"), "r+b") as f:
        f.write(os.urandom(1 << 20))
    disk.works()
    soon("another file is there", lambda: file(n, "app.mdb") != ino)
    g.shows(n, "SELECT count(*) FROM t WHERE a < 0", [["2"]], "app")
    soon("well", lambda: health(s, "app")[0] == "well")
    w.end()
    g.whole()
    w_rows = ask(g.servers[g.leader("other")], "SELECT count(*) FROM t", "other")
    check(int(w_rows[0][0]) >= len(w.done), "nothing of the other database is lost")

    # The system database is damaged while it is sick: all come with it.
    n = [m for m in (1, 2, 3) if m != g.leader("postgres")][0]
    s, disk, ino, said = g.servers[n], disks[n], file(n, "catalog.mdb"), len(g.servers[n].said())
    disk.fails([WRITE], "catalog.mdb")
    ask(g.servers[g.leader("postgres")], "CREATE ROLE damaged")
    # Nobody logs in there meanwhile: the roles are not known.
    soon("the system database is sick", lambda: "the system database takes no writers" in s.said()[said:])
    with open(os.path.join(g.dirs[n], "global", "catalog.mdb"), "r+b") as f:
        f.write(os.urandom(1 << 20))
    disk.works()
    soon("another file is there", lambda: file(n, "catalog.mdb") != ino)
    g.shows(n, "SELECT count(*) FROM pg_roles WHERE rolname = 'damaged'", [["1"]])
    for db in (None, "app", "other"):
        soon("%s is well" % db, lambda: health(s, db)[0] == "well")
    g.whole()

    # The group's log: it is opened again when the disk works, and the log of msqld has a line of it, not one each second.
    n = g.leader("app")
    s, said = g.servers[n], len(g.servers[n].said())
    w = Writer(list(g.servers.values()), "app", table="u", group=True)
    ask(s, "CREATE TABLE u (a int)", "app")
    soon("rows", lambda: len(w.done) > 20)
    disks[n].fails([WRITE, FLUSH], "group.log")
    time.sleep(4)
    disks[n].works()
    soon("the group is open again", lambda: "the group is open again after" in s.said()[said:])
    g.whole()
    rows = len(w.done)
    soon("written again", lambda: len(w.done) > rows + 20)
    w.end()
    for m, x in g.live().items():
        w.all_there(x)
        w.verify(x, "after errors of the group's log, server %d" % m)
    check(s.said()[said:].count("is to be opened again") <= 3, "the log is calm: " + s.said()[said:])
    g.stop()



# Another server gives a database, and the disk of this one does not take the files (docs/self-healing-design.md, 5).
def files():
    disks = {n: Disk("files%d" % n) for n in (1, 2, 3)}
    g = Group("f", databases=("app", "other"))

    def start(n):
        _ns["ENV"] = disks[n].env()
        g.start(n)
    for n in (1, 2, 3):
        start(n)
    for db in ("app", "other"):
        ask(g.servers[g.leader(db)], "CREATE TABLE t (a int)", db)
    g.whole()
    marks = []

    def inode(n, name):
        return os.stat(os.path.join(g.dirs[n], "global" if name == "catalog.mdb" else "", name)).st_ino

    # `name` is sick at server n, and its file is damaged meanwhile.
    def damaged(n, name):
        disks[n].fails([WRITE], name)
        said = len(g.servers[n].said())
        marks.append(len(marks))
        ask(g.servers[g.leader("app")], "INSERT INTO t VALUES (%d)" % -len(marks), "app")
        if name == "catalog.mdb":
            # If it is this server that leads, it says that the others have it.
            c = connect(g.servers[g.leader("postgres")])
            e = error_of(c, "CREATE ROLE r%d" % len(marks))
            check(not e or e.get("C") == "40003", "a role is made: %s" % e)
            c.terminate()
        soon("%s is sick" % name, lambda: "takes no writers, and is opened again" in g.servers[n].said()[said:])
        with open(os.path.join(g.dirs[n], "global" if name == "catalog.mdb" else "", name), "r+b") as f:
            f.write(os.urandom(1 << 20))

    def whole(n, name, ino):
        soon("another file of %s is there" % name, lambda: inode(n, name) != ino)
        g.shows(n, "SELECT count(*) FROM t WHERE a < 0", [[str(len(marks))]], "app")
        soon("well", lambda: health(g.servers[n], "app")[0] == "well")
        g.whole()
        check(not os.path.exists(os.path.join(g.dirs[n], "global", "incoming")), "nothing of the copy is left")

    # There is no room for the copy. Another one is asked for after a pause, and its files can't be put in their places for a while.
    n = [m for m in (1, 2, 3) if m != g.leader("app")][0]
    s, disk, ino = g.servers[n], disks[n], inode(n, "app.mdb")
    w = Writer(list(g.servers.values()), "other", group=True)
    damaged(n, "app.mdb")
    disk.works()
    disk.fails([WRITE], "global/incoming/", errno.ENOSPC)
    soon("the first copy is not taken", lambda: "the state of another server can't be taken: " in s.said())
    at = time.time()
    disk.works()
    disk.fails([NAME], "global/incoming/aside")
    h = soon("it is told when the next one is asked for", lambda: (lambda h: h[0] == "stopped" and h[5] == "t" and h)(health(s, "app")))
    check(h[2] == "1", "one was tried: %s" % h)
    check(inode(n, "app.mdb") == ino, "its own file is there")
    time.sleep(4)
    check("the state of another server came" not in s.said(), "none came within the pause")
    soon("the files are here, and not in their places", lambda: "can't be put in their places, and it is tried again" in s.said())
    check(time.time() - at > 8, "a pause between them: %.1f s" % (time.time() - at))
    soon("it is told why", lambda: "can't be put in their places" in (health(s, "app")[3] or ""))
    c = connect(s, "other")
    there = int(q(c, "SELECT count(*) FROM t")[0][0])
    check(there > 0, "the other database is served")
    c.terminate()
    try:
        connect(s, "app")
        check(False, "app is not served")
    except PgError as e:
        check(e.fields.get("C") == "57P03", "app is not served: %s" % e.fields)
    # The last step fails, after the files were moved.
    disk.fails([NAME], "global/group.state.new")
    time.sleep(3)
    check("well" != health(s, "app")[0], "it is not done yet")
    disk.works()
    whole(n, "app.mdb", ino)
    check(s.said().count("the state of another server came") == 1, "one copy came: " + s.said())
    w.end()
    for x in g.live().values():
        w.all_there(x)
        w.verify(x, "after a copy that had to wait")

    # With the system database too. And a server that is stopped while the files wait goes on with them at its next start.
    for stops in (False, True):
        n = n % 3 + 1
        s, disk, ino, said = g.servers[n], disks[n], inode(n, "catalog.mdb"), len(g.servers[n].said())
        damaged(n, "catalog.mdb")
        disk.works()
        disk.fails([NAME], "global/incoming/aside")
        soon("the files are here, and not in their places", lambda: "can't be put in their places, and it is tried again" in s.said()[said:])
        if stops:
            at = time.time()
            s.stop()
            check(time.time() - at < 10, "it stops at once: %.1f s" % (time.time() - at))
            disk.works()
            start(n)
        else:
            time.sleep(2)
            disk.works()
        whole(n, "catalog.mdb", ino)
        g.shows(n, "SELECT count(*) FROM pg_roles WHERE rolname = 'r%d'" % len(marks), [["1"]])
    g.stop()



# Blocks of a database are damaged while its server runs (docs/self-healing-design.md, 6).
NEEDLE = b"a needle in the file"


def spoil(path):
    with open(path, "r+b") as f:
        data, at, n = f.read(), -1, 0
        while (at := data.find(NEEDLE, at + 1)) >= 0:
            f.seek(at)
            f.write(b"A")
            n += 1
        os.fsync(f.fileno())
    check(n > 1000, "the rows are in the file: %d" % n)


def damage():
    rows = "INSERT INTO n SELECT i, '%s ' || i FROM generate_series(1, 5000) i" % NEEDLE.decode()
    reads = "SELECT count(*) FROM n WHERE s LIKE 'a needle%'"
    _ns["ENV"] = dict(os.environ, TMPDIR=WORK)

    # A server alone: this table can't be read, all else can, and it is told which block it is.
    data = os.path.join(WORK, "damaged")
    s = Server("--data", data)
    for db in ("app", "other"):
        ask(s, "CREATE DATABASE " + db)
        ask(s, "CREATE TABLE n (a int, s text)", db)
        ask(s, "CREATE TABLE t (a int)", db)
        ask(s, rows, db)
    # A server that has just begun does not have the rows in its memory.
    s.stop()
    s = Server("--data", data)
    spoil(os.path.join(data, "app.mdb"))
    check(health(s, "app")[0] == "well", "nobody has read it yet")

    def code(s, db):
        c = connect(s, db)
        try:
            return error_of(c, reads).get("C")
        finally:
            c.terminate()
    check(code(s, "app") == "XX001", "the damaged rows are not read")
    h = soon("it is told", lambda: (lambda h: h[0] == "damaged" and h)(health(s, "app")))
    check("its bytes hash to" in h[3] and h[5] == "f", "which block it is: %s" % h)
    check(s.said().count("database app is damaged") == 1, "the log has it once: " + s.said())
    ask(s, "INSERT INTO t VALUES (1)", "app")
    check(ask(s, "SELECT a FROM t", "app") == [["1"]], "another table is read and written")
    check(code(s, "other") is None and health(s, "other")[0] == "well", "the other database is well")
    time.sleep(1.5)
    check(s.said().count("database app is damaged") == 1, "still once")
    s.stop()

    # The server that leads: another one leads, and the copy comes while this one goes on.
    g = Group("d", databases=("app", "other"))
    g.start(1, 2, 3)
    n = g.leader("app")
    ask(g.servers[n], "CREATE TABLE n (a int, s text)", "app")
    ask(g.servers[n], rows, "app")
    for m in (1, 2, 3):
        g.shows(m, reads, [["5000"]], "app")
    g.whole()
    g.stop()
    g.start(1, 2, 3)
    for follows in (False, True):
        g.whole()
        n = g.leader("app")
        if follows:
            n = n % 3 + 1
        if follows:
            g.servers[n].stop()
            g.start(n)
            g.whole()
        s, path = g.servers[n], os.path.join(g.dirs[n], "app.mdb")
        spoil(path)
        ino, said = os.stat(path).st_ino, len(s.said())
        ask(g.servers[g.leader("other")], "CREATE TABLE w%d (a int)" % follows, "other")
        w = Writer(list(g.servers.values()), "other", table="w%d" % follows, group=True)
        # Whoever reads meets it. On a server that has just begun the rows are in nobody's memory.
        codes = set()

        def read():
            try:
                codes.add(code(s, "app"))
            except GONE:
                codes.add("gone")
            return os.stat(path).st_ino != ino
        soon(lambda: "another file is there, %s: %s" % (codes, s.said()[said:]), read)
        check("XX001" in codes, "a reader met it: %s" % codes)
        g.shows(n, reads, [["5000"]], "app")
        soon("well", lambda: health(s, "app")[0] == "well")
        check(s.said()[said:].count("the state of another server came") == 1, "one copy: " + s.said()[said:])
        check(("is to lead" in s.said()[said:]) == (not follows), "who leads gives it away first: " + s.said()[said:])
        w.end()
        g.whole()
        for x in g.live().values():
            w.all_there(x)
            w.verify(x, "after a damaged block")
    g.stop()


def noise(path):
    with open(path, "r+b") as f:
        f.write(os.urandom(1 << 20))


def empty(path):
    open(path, "w").close()


def text(path):
    with open(path, "w") as f:
        f.write("no database")


def login(s, db, user="postgres"):
    try:
        connect(s, db).terminate()
        return {}
    except PgError as e:
        return e.fields


# What is not whole when a server starts (docs/self-healing-design.md, 7).
def starts():
    disk = Disk("starts")
    data = os.path.join(WORK, "starts")
    at = lambda name: os.path.join(data, name)
    told = lambda words, *args: (lambda r: check(r[0] != 0 and words in r[1], "msqld does not start, and says %s: %s" % (words, r)))(_ns["one_line"]("--data", data, *args))
    owners = lambda s: dict(ask(s, "SELECT d.datname, pg_get_userbyid(d.datdba) FROM pg_database d"))
    oids = lambda s: dict(ask(s, "SELECT datname, oid FROM pg_database"))

    # The first start is cut short, before the directory of the system database has its name.
    for kind, only in ((FLUSH, "global.new"), (NAME, "global.new/catalog.mdb"), (NAME, "global.new")):
        shutil.rmtree(data, ignore_errors=True)
        disk.fails([kind], only, DIES)
        _ns["ENV"] = disk.env()
        check(not Server("--data", data).port, "the first start ends at %s" % only)
        check(not os.path.exists(at("global")), "nothing has the name yet")
        disk.works()
        s = start(disk, "--data", data)
        check(sorted(os.listdir(data)) == ["global", "postgres.mdb"], "what is there: %s" % os.listdir(data))
        s.stop()

    s = start(disk, "--data", data)
    ask(s, "CREATE ROLE keeper")
    ask(s, "CREATE ROLE guest LOGIN CREATEDB")
    for db in ("app", "bad OWNER keeper"):
        ask(s, "CREATE DATABASE " + db)
        ask(s, "CREATE TABLE t AS SELECT 7 AS a", db.split()[0])
    was = oids(s)
    s.stop()
    path, whole = at("bad.mdb"), os.path.join(WORK, "whole.mdb")
    shutil.copyfile(path, whole)

    # A damaged file: the others are served, and the file can be put back.
    for times, spoils in enumerate((noise, empty, text)):
        spoils(path)
        size = os.path.getsize(path)
        s = start(disk, "--data", data)
        check("database bad can't be opened, and the others are served: " in s.said(), "the log says so: " + s.said())
        h = health(s, "bad")
        check(h[0] == "damaged" and h[3] and h[4] == "t" and h[5] == "f", "msql_health: %s" % h)
        check(all(health(s, d)[0] == "well" for d in (None, "app", "postgres")), "the others are well")
        e = login(s, "bad")
        check(e.get("C") == "58030" and "can't be opened" in e.get("M", "") and "bad.mdb" in e.get("D", ""), "a login: %s" % e)
        check(login(s, "none").get("C") == "3D000", "one that is not there is another thing")
        ask(s, "INSERT INTO t VALUES (8)", "app")
        c = connect(s)
        for sql in ("CREATE DATABASE bad", "ALTER DATABASE bad RENAME TO b", "CREATE DATABASE b TEMPLATE bad"):
            e = error_of(c, sql)
            check(e.get("C") == "58030" and "can't be opened" in e.get("M", ""), "%s: %s" % (sql, e))
        e = error_of(c, "DROP ROLE keeper")
        check(e.get("C") == "55000" and "bad" in e.get("M", ""), "what it owns there is not known: %s" % e)
        q(c, "CREATE DATABASE new%d" % times)
        check(owners(s)["new%d" % times] == "postgres", "a new one has its own owner")
        q(c, "SET ROLE guest")
        e = error_of(c, "DROP DATABASE bad")
        check(e.get("C") == "42501", "only a superuser drops it: %s" % e)
        check(error_of(c, "DROP DATABASE none").get("C") == "3D000" and not error_of(c, "DROP DATABASE IF EXISTS none"), "one that is not there")
        c.terminate()
        time.sleep(1.5)
        check(health(s, "bad")[2] == "0", "it is not tried again")
        check(os.path.getsize(path) == size, "nobody touched the file")
        s.stop()
        shutil.copyfile(whole, path)
        s = start(disk, "--data", data)
        check(ask(s, "SELECT a FROM t", "bad") == [["7"]] and owners(s)["bad"] == "keeper", "with its file it is as it was: %s" % owners(s))
        now = oids(s)
        check(now["bad"] == was["bad"] and len(set(now.values())) == len(now), "OIDs: %s, were %s" % (now, was))
        s.stop()

    # It is dropped, and its name is free.
    noise(path)
    os.makedirs(at("bad.actors"))
    s = start(disk, "--data", data)
    ask(s, "DROP DATABASE bad")
    check(not os.path.exists(path) and not os.path.exists(at("bad.actors")), "its files are gone: %s" % os.listdir(data))
    check(health(s, "bad") is None and login(s, "bad").get("C") == "3D000", "it is no more")
    ask(s, "CREATE DATABASE bad")
    check(owners(s)["bad"] == "postgres", "another one of the name has another owner")
    ask(s, "DROP ROLE keeper")
    ask(s, "ALTER DATABASE bad OWNER TO guest")
    s.stop()

    # The disk fails at the start: it is tried again. Meanwhile others are made.
    disk.fails([READ], "bad.mdb")
    s = start(disk, "--data", data)
    check("database bad can't be opened yet" in s.said(), "the log: " + s.said())
    h = health(s, "bad")
    check(h[0] == "sick" and h[5] == "t", "msql_health: %s" % h)
    check(login(s, "bad").get("C") == "57P03", "a login: %s" % login(s, "bad"))
    for sql in ("DROP DATABASE bad", "CREATE DATABASE bad"):
        c = connect(s)
        check(error_of(c, sql).get("C") == "58030", sql)
        c.terminate()
    ask(s, "CREATE DATABASE meanwhile")
    disk.works()
    healed(s, 1, "bad")
    check(login(s, "bad") == {} and owners(s)["bad"] == "guest" and owners(s)["meanwhile"] == "postgres", "owners: %s" % owners(s))
    check(len(set(oids(s).values())) == len(oids(s)), "OIDs: %s" % oids(s))
    s.stop()

    # It was damaged while the disk failed.
    shutil.copyfile(path, whole)
    disk.fails([READ], "bad.mdb")
    s = start(disk, "--data", data)
    noise(path)
    disk.works()
    soon("it is damaged", lambda: health(s, "bad")[0] == "damaged")
    check(login(s, "bad").get("C") == "58030", "a login: %s" % login(s, "bad"))
    s.stop()
    shutil.copyfile(whole, path)

    # A commit of both a database and the system database, and nobody can say whether the database has it: then it is kept.
    for lost in (False, True):
        s = start(disk, "--data", data)
        c = connect(s, "bad")
        q(c, "BEGIN")
        q(c, "CREATE ROLE doubt%d" % lost)
        q(c, "CREATE TABLE doubt%d (a int)" % lost)
        disk.fails([FLUSH], "bad.mdb", DIES)
        try:
            c.query("COMMIT")
            check(False, "msqld ends in the middle of a commit")
        except GONE:
            pass
        check(s.p.wait(timeout=30) == 9, "it ended there")
        s.ended = True
        disk.works()
        shutil.copyfile(path, whole)
        if lost:
            noise(path)
        s = start(disk, "--data", data)
        check(("in doubt: kept (that may be bad" if lost else "in doubt: kept (its database recorded it)") in s.said(), "what became of it: " + s.said())
        check(ask(s, "SELECT count(*) FROM pg_roles WHERE rolname = 'doubt%d'" % lost) == [["1"]], "the role is there")
        s.stop()
        shutil.copyfile(whole, path)
        s = start(disk, "--data", data)
        check(ask(s, "SELECT count(*) FROM doubt%d" % lost, "bad") == [["0"]], "and the table")
        s.stop()

    # The system database of a server alone.
    catalog = os.path.join(data, "global", "catalog.mdb")
    shutil.copyfile(catalog, whole)
    for spoils in (noise, empty):
        spoils(catalog)
        told("the system database, which has the roles, their passwords and the owners of databases, can't be opened")
    os.remove(catalog)
    told("catalog.mdb is not there: it has the roles")
    told("catalog.mdb is not there: it has the roles", "--make-group")
    check(not os.path.exists(catalog), "none was made")
    shutil.copyfile(whole, catalog)
    s = start(disk, "--data", data)
    check(owners(s)["bad"] == "guest", "with the file all is as it was")
    s.stop()
    os.rename(at("global"), os.path.join(WORK, "global.away"))
    s = start(disk, "--data", data)
    check(ask(s, "SELECT count(*) FROM pg_roles WHERE rolname = 'guest'") == [["0"]] and ask(s, "SELECT count(*) FROM doubt1", "bad") == [["0"]], "without the directory it begins without roles")
    s.stop()

    # No database can be opened: nobody could log in.
    for f in os.listdir(data):
        if f.endswith(".mdb"):
            noise(at(f))
    told("postgres.mdb")
    told("postgres.mdb", "--make-group")

    # One of a group: the system database comes from another server.
    g = Group("s", databases=("app",))
    g.start(1, 2, 3)
    ask(g.servers[g.leader("app")], "CREATE TABLE t (a int)", "app")
    for times, spoils in enumerate((noise, os.remove, empty)):
        g.whole()
        n = g.leader("postgres") if times == 1 else g.leader("postgres") % 3 + 1
        ask(g.servers[g.leader("postgres")], "CREATE ROLE g%d" % times)
        g.whole()
        g.servers[n].stop()
        ask(g.servers[g.leader("app")], "INSERT INTO t VALUES (%d)" % times, "app")
        spoils(os.path.join(g.dirs[n], "global", "catalog.mdb"))
        g.start(n)
        s = g.servers[n]
        check("the system database can't be opened, and is asked of the other servers: " in s.said(), "the log: " + s.said())
        g.shows(n, "SELECT count(*) FROM pg_roles WHERE rolname LIKE 'g_'", [[str(times + 1)]])
        g.shows(n, "SELECT count(*) FROM t", [[str(times + 1)]], "app")
        for db in (None, "app", "postgres"):
            soon("%s is well" % db, lambda: health(s, db)[0] == "well")
        g.whole()
    # Both it and a database.
    n = g.leader("app") % 3 + 1
    g.servers[n].stop()
    noise(os.path.join(g.dirs[n], "global", "catalog.mdb"))
    noise(os.path.join(g.dirs[n], "app.mdb"))
    g.start(n)
    g.shows(n, "SELECT count(*) FROM t", [["3"]], "app")
    g.whole()
    g.stop()


def main():
    shutil.rmtree(WORK, ignore_errors=True)
    os.makedirs(WORK)
    try:
        {"alone": alone, "swmr": alone, "group": group, "files": files, "damage": damage, "starts": starts}[KIND]()
    finally:
        for s in _ns["running"]:
            if s.there():
                s.kill()
    if failures:
        sys.stderr.write(open(os.path.join(WORK, "log")).read()[-12000:])
        print("%d failures" % len(failures))
        sys.exit(1)
    print("ok")


main()
