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

# MC-c (docs/msqld-copies-design.md, 13): three msqld with the same databases. What is refused at a start; what one server commits the
# others show; what a session of a follower may do; the lead given away at a stop, and taken when the leader is killed while clients write:
# what a client was told is committed is on every server, and what it was told is not, is on none; a server that was away catches up.
#
#   copies_test.py MSQLD WORKDIR

import os
import shutil
import signal
import socket
import subprocess
import sys
import threading
import time

MSQLD, WORK = sys.argv[1], sys.argv[2]

_src = open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "msqld_test.py")).read()
_ns = {"__name__": "msqld_copies_client"}
_argv = sys.argv
sys.argv = [_argv[0], MSQLD, WORK]
exec(compile(_src[:_src.rindex("\nmain()")], "msqld_test.py", "exec"), _ns)
sys.argv = _argv
Client, PgError, rows_of, check, failures = _ns["Client"], _ns["PgError"], _ns["rows_of"], _ns["check"], _ns["failures"]

READ_WRITE = "cannot set transaction read-write mode during recovery"
running = []


class Server:
    def __init__(self, *args):
        self.log = open(os.path.join(WORK, "log"), "a+")
        self.from_ = self.log.seek(0, 2)
        self.p = subprocess.Popen([MSQLD, "--listen", "127.0.0.1:0", "--threads", "3", *args], stdout=subprocess.PIPE, stderr=self.log, text=True)
        running.append(self)
        line = self.p.stdout.readline()
        self.port = int(line.split("127.0.0.1:")[1].split(",")[0]) if "listening on" in line else None
        if not self.port:
            self.p.wait(timeout=30)

    def said(self):
        self.log.seek(self.from_)
        return self.log.read()

    def stop(self):
        self.p.send_signal(signal.SIGTERM)
        code = self.p.wait(timeout=60)
        check(code == 0, "msqld exits 0 at SIGTERM (was %s): %s" % (code, self.said()))

    def kill(self):
        self.p.kill()
        self.p.wait()

    def there(self):
        return self.p.poll() is None


def q(c, sql):
    res, err = c.query(sql)
    check(err is None, "%s: %s" % (sql, err and err.fields))
    return rows_of(res) if err is None and res else []


def error_of(c, sql):
    res, err = c.query(sql)
    return err.fields if err else {}


def refused(c, sql, code, words=""):
    e = error_of(c, sql)
    check(e.get("C") == code and words in e.get("M", ""), "%s: %s wanted, was %s" % (sql, code, e))
    return e


def connect(s, db="postgres"):
    return Client(s.port, user="postgres", params={"database": db})


def soon(what, fn, seconds=30):
    till = time.time() + seconds
    while True:
        try:
            r = fn()
        except (PgError, OSError, EOFError):
            r = None
        if r:
            return r
        if time.time() > till:
            check(False, "in %d s: %s" % (seconds, what))
            for s in running:
                sys.stderr.write(s.said())
            sys.exit(1)
        time.sleep(0.02)


def ask(s, sql, db="postgres"):
    c = connect(s, db)
    try:
        return q(c, sql)
    finally:
        c.terminate()


def one_line(*args):
    r = subprocess.run([MSQLD, "--listen", "127.0.0.1:0", *args], capture_output=True, text=True, timeout=60)
    return r.returncode, r.stdout + r.stderr


class Group:
    def __init__(self, name, databases=("app",), setup=()):
        self.dirs = {n: os.path.join(WORK, "%s_%d" % (name, n)) for n in (1, 2, 3)}
        for d in self.dirs.values():
            shutil.rmtree(d, ignore_errors=True)
        s = Server("--data", self.dirs[1])
        c = connect(s)
        for d in databases:
            q(c, "CREATE DATABASE " + d)
        for sql in setup:
            q(c, sql)
        c.terminate()
        s.stop()
        code, said = one_line("--data", self.dirs[1], "--make-group")
        check(code == 0 and "is ready for a group" in said, "--make-group: %s %s" % (code, said))
        for n in (2, 3):
            shutil.copytree(self.dirs[1], self.dirs[n])
        socks = [socket.socket() for _ in self.dirs]
        for x in socks:
            x.bind(("127.0.0.1", 0))
        self.copies = ",".join("%d=127.0.0.1:%d" % (n, x.getsockname()[1]) for n, x in zip(self.dirs, socks))
        for x in socks:
            x.close()
        self.servers = {}

    def start(self, *which):
        for n in which:
            self.servers[n] = Server("--data", self.dirs[n], "--copies", self.copies, "--copy", str(n), "--copies-plain")
            check(self.servers[n].port, "server %d starts: %s" % (n, self.servers[n].said()))

    def live(self):
        return {n: s for n, s in self.servers.items() if s.there()}

    # The server that leads database `db`, and says so.
    def leader(self, db="postgres"):
        def find():
            for n, s in self.live().items():
                try:
                    if ask(s, "SELECT state FROM msql_copies WHERE datname = '%s'" % db) == [["leads"]]:
                        return n
                except (PgError, OSError, EOFError):
                    pass
        return soon("a server leads " + db, find)

    def followers(self, db="postgres"):
        n = self.leader(db)
        return [m for m in self.live() if m != n]

    def shows(self, n, sql, rows, db="postgres"):
        last = []

        def look():
            # What makes it possible may be on its way.
            c = connect(self.servers[n], db)
            res, err = c.query(sql)
            c.terminate()
            last[:] = [err.fields if err else rows_of(res)]
            return last[0] == rows
        return soon("server %d shows %s for %s" % (n, rows, sql), look)

    # All three have a vote, and what the leader has: one of them may go. One that was killed may have lost the end of its log.
    def whole(self):
        def look():
            own = [ask(s, "SELECT confirmed, trouble FROM msql_group WHERE here")[0] for s in self.live().values()]
            return len(own) == 3 and all(t is None for _, t in own) and int(own[self.at(lead)][0]) <= min(int(c) for c, _ in own) + 50
        lead = self.leader()
        return soon("all servers have a vote", look)

    def at(self, n):
        return list(self.live()).index(n)

    def stop(self):
        for s in self.live().values():
            s.stop()


def refusals():
    d = os.path.join(WORK, "refused")
    shutil.rmtree(d, ignore_errors=True)
    s = Server("--data", d)
    s.stop()
    two = ("--copies", "1=127.0.0.1:4001,2=127.0.0.1:4002")
    for args, words in ((two, "--copies and --copy go together"),
                        (("--copy", "1"), "--copies and --copy go together"),
                        ((*two, "--copy", "3", "--copies-plain"), "--copies has no such server"),
                        ((*two, "--copy", "1"), "--copies-plain"),
                        (("--copies", "1=127.0.0.1:4001,1=127.0.0.1:4002", "--copy", "1"), "server 1 is there twice"),
                        (("--copies", "1=127.0.0.1:4001,2=127.0.0.1:4001", "--copy", "1"), "have one address"),
                        (("--copies", "1=127.0.0.1", "--copy", "1"), "ID=HOST:PORT"),
                        (("--copies", "1=example:4001", "--copy", "1"), "is not an IPv4 address"),
                        ((*two, "--copy", "1", "--copies-plain", "--no-sync"), "do not go together"),
                        ((*two, "--copy", "1", "--copies-plain"), "is no group's")):
        code, said = one_line("--data", d, *args)
        check(code != 0 and words in said, "%s: \"%s\" wanted, was %s %s" % (args, words, code, said))
    code, said = one_line("--data", d, "--make-group")
    check(code == 0, "--make-group: " + said)
    code, said = one_line("--data", d)
    check(code != 0 and "has copies on other servers" in said, "a group's directory without --copies: " + said)
    # One server is a group too, and stays the server that it was.
    s = Server("--data", d, "--copies", "1=127.0.0.1:4001", "--copy", "1")
    check(s.port, "a group of one server: " + s.said())
    soon("a group of one server leads", lambda: ask(s, "SELECT state FROM msql_copies") == [["leads"]])
    ask(s, "CREATE TABLE t(a int); INSERT INTO t VALUES (1)")
    s.stop()
    code, said = one_line("--data", d, "--copies", "2=127.0.0.1:4001", "--copy", "2")
    check(code != 0 and "is of server 1" in said, "another number: " + said)
    s = Server("--data", d, "--copies", "1=127.0.0.1:4001", "--copy", "1")
    check(soon("its rows are there", lambda: ask(s, "SELECT a FROM t")) == [["1"]], "the rows of a group of one server")
    s.stop()


def sessions(g):
    lead = g.leader("app")
    w = connect(g.servers[lead], "app")
    q(w, "CREATE TABLE t(id int PRIMARY KEY, s text)")
    q(w, "CREATE SEQUENCE sq")
    q(w, "INSERT INTO t SELECT i, 'row ' || i FROM generate_series(1, 1000) i")
    q(w, "CREATE VIEW v AS SELECT count(*) AS n FROM t")
    check(q(w, "SELECT pg_is_in_recovery()") == [["f"]], "the leader is not in recovery")
    others = g.followers("app")
    check(len(others) == 2, "two follow")
    for n in others:
        g.shows(n, "SELECT n FROM v", [["1000"]], "app")
        c = connect(g.servers[n], "app")
        check(c.status.get("in_hot_standby") == "on", "in_hot_standby is reported at the start: %s" % c.status)
        for sql in ("SHOW transaction_read_only", "SHOW in_hot_standby"):
            check(q(c, sql) == [["on"]], sql)
        check(q(c, "SELECT pg_is_in_recovery()") == [["t"]], "a follower is in recovery")
        for sql in ("INSERT INTO t VALUES (0)", "UPDATE t SET s = ''", "DELETE FROM t", "CREATE TABLE u(a int)", "DROP TABLE t", "SELECT nextval('sq')",
                    "SELECT * FROM t WHERE id = 1 FOR UPDATE", "LISTEN x", "NOTIFY x", "SELECT pg_notify('x', '')"):
            e = refused(c, sql, "25006", "this server follows another one")
            check("The server that leads is server %d" % lead in e.get("D", ""), "%s: the leader's name: %s" % (sql, e))
        q(c, "UNLISTEN *")
        refused(c, "BEGIN READ WRITE", "0A000", READ_WRITE)
        q(c, "BEGIN")
        refused(c, "SET transaction_read_only = off", "0A000", READ_WRITE)
        q(c, "ROLLBACK")
        q(c, "BEGIN READ ONLY")
        check(q(c, "SELECT count(*) FROM t") == [["1000"]], "a block that reads")
        q(c, "COMMIT")
        q(c, "BEGIN")
        refused(c, "SELECT * FROM t FOR UPDATE", "25006")
        q(c, "ROLLBACK")
        refused(c, "SELECT * FROM changes_of('t')", "25006")
        # A plan made here stays right when the lead comes and goes.
        c.terminate()
    # What needs the group's databases or the server's.
    refused(w, "CREATE DATABASE x", "0A000", "one of a group")
    refused(w, "DROP DATABASE other", "0A000", "one of a group")
    refused(w, "CREATE ROLE ann", "0A000", "one of a group")
    # A temporary table is the session's own.
    q(w, "CREATE TEMP TABLE mine(a int)")
    q(w, "INSERT INTO mine VALUES (1), (2)")
    check(q(w, "SELECT count(*) FROM mine JOIN t ON t.id = mine.a") == [["2"]], "a temporary table on the leader")
    q(w, "DROP TABLE mine")
    c = connect(g.servers[others[0]], "app")
    e = error_of(c, "CREATE TEMP TABLE mine(a int)")
    check(e.get("C") in (None, "25006"), "a temporary table on a follower: %s" % e)
    c.terminate()
    # The views of the server.
    rows = ask(g.servers[lead], "SELECT server, here, leads, connected FROM msql_group ORDER BY server")
    check(len(rows) == 3 and [r[0] for r in rows if r[1] == "t"] == [str(lead)], "msql_group: %s" % rows)
    rows = ask(g.servers[lead], "SELECT datname, state FROM msql_copies ORDER BY datname")
    check([r[0] for r in rows] == ["app", "other", "postgres"], "msql_copies: %s" % rows)
    w.terminate()


# The lead goes at the leader's stop: a session that listens hears of it, the others lead soon, and the server comes back with all.
def handed(g):
    lead = g.leader("app")
    s = g.servers[lead]
    q(connect(s, "app"), "INSERT INTO t VALUES (2001, 'before')")
    s.stop()
    t0 = time.time()
    after = g.leader("app")
    took = time.time() - t0
    check(after != lead, "another server leads")
    check(took < 5, "the lead was handed over: %.1f s" % took)
    ask(g.servers[after], "INSERT INTO t VALUES (2002, 'after')", "app")
    g.start(lead)
    g.shows(lead, "SELECT id FROM t WHERE id > 2000 ORDER BY id", [["2001"], ["2002"]], "app")


def killed(g, rounds):
    lead = g.leader("app")
    ask(g.servers[lead], "CREATE TABLE k(id bigint PRIMARY KEY, a int, b int)", "app")
    ends, told, unknown, none = threading.Event(), set(), set(), set()
    lock = threading.Lock()

    def writes(me):
        i, c = 0, None
        while not ends.is_set():
            if not c:
                for s in list(g.live().values()):
                    try:
                        c = connect(s, "app")
                        if c.status.get("in_hot_standby") == "off":
                            break
                        c.terminate()
                    except (PgError, OSError, EOFError):
                        pass
                    c = None
            if not c:
                time.sleep(0.02)
                continue
            i += 1
            key = me * 10**9 + i
            try:
                res, err = c.query("BEGIN; INSERT INTO k VALUES (%d, %d, 1); INSERT INTO k VALUES (-%d, %d, 2); COMMIT" % (key, i, key, i))
            except (OSError, EOFError):
                c = None
                with lock:
                    unknown.add(key)
                continue
            with lock:
                if err is None:
                    told.add(key)
                elif err.code in ("40003", "57P01"):
                    unknown.add(key)
                else:
                    none.add(key)
            if err is not None:
                try:
                    c.terminate()
                except OSError:
                    pass
                c = None
    threads = [threading.Thread(target=writes, args=(i + 1,), daemon=True) for i in range(4)]
    for t in threads:
        t.start()
    for _ in range(rounds):
        g.whole()
        lead = g.leader("app")
        n = len(told)
        soon("clients write", lambda: len(told) > n + 20)
        g.servers[lead].kill()
        n = len(told)
        soon("clients write to the next leader", lambda: len(told) > n + 20)
        g.start(lead)
    ends.set()
    for t in threads:
        t.join()
    lead = g.leader("app")
    want = ask(g.servers[lead], "SELECT id FROM k ORDER BY id", "app")
    there = {int(r[0]) for r in want}
    check(not told - there, "told that it is committed, and it is not there: %s" % sorted(told - there)[:5])
    check(not none & there, "told that it is not committed, and it is there: %s" % sorted(none & there)[:5])
    check(all(-k in there for k in there), "a transaction is there as a whole")
    check(there - {-k for k in told | unknown} <= told | unknown | {-k for k in told | unknown}, "nothing that nobody wrote")
    for n in g.live():
        g.shows(n, "SELECT id FROM k ORDER BY id", want, "app")
    print("killed: %d told, %d not known, %d refused" % (len(told), len(unknown), len(none)))


# Sessions that are there when the lead goes.
def watched(g):
    lead = g.leader("app")
    s = g.servers[lead]
    ear, writer, reader = connect(s, "app"), connect(s, "app"), connect(s, "app")
    q(ear, "LISTEN x")
    q(writer, "BEGIN")
    q(writer, "INSERT INTO t VALUES (3001, 'never')")
    q(reader, "PREPARE r AS SELECT pg_is_in_recovery()")
    check(q(reader, "EXECUTE r") == [["f"]], "a plan on the leader")
    # The others hear nothing of it while it stands still, and elect one of them.
    s.p.send_signal(signal.SIGSTOP)
    others = {n: x for n, x in g.live().items() if n != lead}
    soon("another one leads", lambda: any(ask(x, "SELECT state FROM msql_copies WHERE datname = 'app'") == [["leads"]] for x in others.values()))
    s.p.send_signal(signal.SIGCONT)
    soon("it follows", lambda: q(reader, "EXECUTE r") == [["t"]])
    check(reader.status.get("in_hot_standby") == "on", "a session hears that its server follows: %s" % reader.status)
    for c, who in ((ear, "a session that listens"), (writer, "a session that writes")):
        try:
            err = None
            while err is None:
                t, b = c.recv()
                if t == b"E":
                    err = Client.fields(b)
        except (EOFError, OSError) as e:
            err = {"M": str(e)}
        check(err.get("C") == "57P01" and "another server" in err.get("M", ""), "%s ends: %s" % (who, err))
    reader.terminate()
    for n in g.live():
        g.shows(n, "SELECT count(*) FROM t WHERE id = 3001", [["0"]], "app")


def main():
    shutil.rmtree(WORK, ignore_errors=True)
    os.makedirs(WORK)
    try:
        refusals()
        g = Group("g", databases=("app", "other"))
        g.start(1)
        # One of three has what the group begins with, and nobody leads.
        c = connect(g.servers[1])
        check(q(c, "SELECT 1") == [["1"]], "one server of three is read")
        refused(c, "CREATE TABLE no(a int)", "25006", "no server is known to lead now")
        c.terminate()
        g.start(2, 3)
        sessions(g)
        handed(g)
        watched(g)
        killed(g, 3)
        g.stop()
    finally:
        for s in running:
            if s.there():
                s.p.send_signal(signal.SIGCONT)
                s.kill()
    if failures:
        sys.stderr.write(open(os.path.join(WORK, "log")).read()[-6000:])
        print("%d failures" % len(failures))
        sys.exit(1)
    print("ok")


main()
