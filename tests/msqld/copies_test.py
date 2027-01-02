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
#   copies_test.py MSQLD WORKDIR [plain | certificates | renewed | named SHIM]
#
# plain, certificates: all of it, with connections of that kind (docs/group-links-design.md, GL5). renewed: what is about certificates alone.
# named: servers that are known by the names of their hosts, which SHIM (hosts_shim.cpp) looks up in a file.

import os
import shlex
import shutil
import signal
import socket
import subprocess
import sys
import threading
import time

MSQLD, WORK = sys.argv[1], sys.argv[2]
KIND = sys.argv[3] if len(sys.argv) > 3 else "plain"
HOSTS = os.path.join(os.path.abspath(WORK), "hosts")
ENV = dict(os.environ, LD_PRELOAD=os.path.abspath(sys.argv[4]), HOSTS_FILE=HOSTS) if KIND == "named" else None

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
        # One for all tells the order; one for each tells who said it.
        self.log = open(os.path.join(WORK, "log_%d" % len(running) if KIND in ("renewed", "named") else "log"), "a+")
        self.from_ = self.log.seek(0, 2)
        self.p = subprocess.Popen([MSQLD, "--listen", "127.0.0.1:0", "--threads", "3", *args], stdout=subprocess.PIPE, stderr=self.log, text=True, env=ENV)
        self.ended = False
        running.append(self)
        line = self.p.stdout.readline()
        self.port = int(line.split("127.0.0.1:")[1].split(",")[0]) if "listening on" in line else None
        if not self.port:
            self.p.wait(timeout=30)

    def said(self):
        self.log.seek(self.from_)
        return self.log.read()

    def stop(self):
        self.ended = True
        self.p.send_signal(signal.SIGTERM)
        code = self.p.wait(timeout=60)
        check(code == 0, "msqld exits 0 at SIGTERM (was %s): %s" % (code, self.said()))

    def kill(self):
        self.ended = True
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
            check(False, "in %d s: %s" % (seconds, what() if callable(what) else what))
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


# Certificates, as docs/group-links-design.md (8) says that they are made.
class Authority:
    KEY = ("-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:prime256v1", "-nodes")

    def __init__(self, at, name):
        os.makedirs(at, exist_ok=True)
        self.at, self.file, self.key = at, os.path.join(at, name + ".crt"), os.path.join(at, name + ".key")
        self.openssl("req", "-x509", *self.KEY, "-subj", "/CN=" + name, "-days", "2", "-keyout", self.key, "-out", self.file)

    @staticmethod
    def openssl(*args):
        r = subprocess.run(["openssl", *args], capture_output=True, text=True)
        if r.returncode:
            raise RuntimeError("openssl %s: %s" % (args, r.stderr))

    # Files BASE.crt and BASE.key; those that are there are replaced. `till`: seconds from now. Returns when it ends, as SQL shows it.
    def sign(self, base, names, till=24 * 3600, uses="serverAuth,clientAuth"):
        at = lambda end: os.path.join(self.at, "%s.%s" % (base, end))
        self.openssl("req", *self.KEY, "-subj", "/CN=" + base, "-keyout", at("key.new"), "-out", at("csr"))
        with open(at("ext"), "w") as f:
            f.write("subjectAltName=%s\nextendedKeyUsage=%s\n" % (names, uses))
        when = lambda t: time.strftime("%Y%m%d%H%M%SZ", time.gmtime(t))
        ends = int(time.time()) + till
        self.openssl("x509", "-req", "-in", at("csr"), "-CA", self.file, "-CAkey", self.key, "-not_before", when(time.time() - 3600), "-not_after", when(ends),
                     "-extfile", at("ext"), "-out", at("crt.new"))
        for end in ("key", "crt"):
            os.replace(at(end + ".new"), at(end))
        return time.strftime("%Y-%m-%d %H:%M:%S+00", time.gmtime(ends))


class Group:
    def __init__(self, name, databases=("app",), setup=(), listens=None):
        self.pki = None
        if KIND != "plain":
            self.pki = Authority(os.path.join(WORK, name + "_pki"), "group")
            self.believed = os.path.join(self.pki.at, "believed.crt")
            shutil.copyfile(self.pki.file, self.believed)
            self.ends = {n: self.pki.sign("db%d" % n, "DNS:db%d.lab" % n) for n in (1, 2, 3)}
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
        check(code == 0 and "begins a new group" in said, "--make-group: %s %s" % (code, said))
        socks = [socket.socket(type=socket.SOCK_DGRAM if self.pki else socket.SOCK_STREAM) for _ in self.dirs]
        for x in socks:
            x.bind(("127.0.0.1", 0))
        self.addresses = {n: "%s:%d" % (("db%d.lab" % n if KIND == "named" else "db%d.lab@127.0.0.1" % n) if self.pki else "127.0.0.1", x.getsockname()[1]) for n, x in zip(self.dirs, socks)}
        self.copies = ",".join("%d=%s" % x for x in self.addresses.items())
        for x in socks:
            x.close()
        self.servers = {}
        self.listens = listens or {}       # the addresses that are given
        # The first one, and the others come to it (docs/group-servers-design.md, 17). Then all stop.
        self.start_as(1, "--copies", "1=" + self.addresses[1], "--copy", "1")
        for n in (2, 3):
            soon("server 1 leads", lambda: ask(self.servers[1], "SELECT DISTINCT state FROM msql_copies") == [["leads"]])
            args = shlex.split(ask(self.servers[1], "SELECT msql_group_add('%s')" % self.addresses[n])[0][0])
            check(args[2:4] == ["--copy", str(n)], "the next server is %d: %s" % (n, args))
            self.start_as(n, *args)
            for m in range(1, n + 1):
                self.shows(m, "SELECT count(*) FROM msql_group WHERE role = 'votes'", [[str(n)]])
        self.stop()
        self.servers = {}

    # How server `n` is known to the others.
    def ways(self, n):
        if not self.pki:
            return ["--copies-plain"]
        return ["--copies-cert", os.path.join(self.pki.at, "db%d.crt" % n), "--copies-key", os.path.join(self.pki.at, "db%d.key" % n), "--copies-ca", self.believed]

    def start(self, *which):
        for n in which:
            self.start_as(n)

    # Its directory knows the rest.
    def start_as(self, n, *args):
        self.servers[n] = Server("--data", self.dirs[n], *args, *self.ways(n), "--copies-log", "1", *(["--copies-listen", self.listens[n]] if n in self.listens else []))
        check(self.servers[n].port, "server %d starts: %s" % (n, self.servers[n].said()))

    def live(self):
        for n, s in self.servers.items():
            if not s.ended and s.port and not s.there():
                s.ended = True
                check(False, "server %d is gone, its code is %s: %s" % (n, s.p.returncode, s.said()))
        return {n: s for n, s in self.servers.items() if s.there()}

    # The server that leads database `db`, and says so.
    def leader(self, db="postgres"):
        def find():
            for n, s in self.live().items():
                try:
                    # The system database too: roles and databases are made there.
                    if ask(s, "SELECT state FROM msql_copies WHERE datname = '%s' OR datname IS NULL" % db) == [["leads"]] * 2:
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
                        (("--copies", "1=10.0.0.256:4001", "--copy", "1"), "\"10.0.0.256\" is no IPv4 address and no name of a host"),
                        (("--copies", "1=[::1]:4001", "--copy", "1"), "IPv6 is not built"),
                        (("--copies", "1=a.lab:4001,2=b.lab:4001", "--copy", "1", "--copies-plain"), "say with --copies-listen ADDRESS"),
                        (("--copies", "1=a.lab:4001,2=b.lab:4001", "--copy", "1", "--copies-plain", "--copies-listen", "0.0.0.0"), "is no group's"),
                        (("--copies", "1=a.lab:4001,2=A.LAB:4001", "--copy", "1"), "have one address"),
                        ((*two, "--copy", "1", "--copies-plain", "--copies-listen", "a.lab"), "--copies-listen a.lab: not an IPv4 address"),
                        (("--copies-listen", "0.0.0.0"), "is no group's"),
                        (("--copies", "1=@127.0.0.1:4001", "--copy", "1"), "server 1: the name is missing"),
                        (("--copies", "1=a@127.0.0.1:4001,2=b@127.0.0.1:4001", "--copy", "1"), "have one address"),
                        ((*two, "--copy", "1"), "--copies-cert, --copies-key and --copies-ca"),
                        ((*two, "--copy", "1", "--copies-cert", "a", "--copies-key", "b"), "go together"),
                        ((*two, "--copy", "1", "--copies-plain", "--copies-ca", "c"), "without certificates"),
                        (("--copies-ca", "c"), "go together"),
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
    soon("a group of one server leads", lambda: ask(s, "SELECT DISTINCT state FROM msql_copies") == [["leads"]])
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
    # What was written there is seen here by who waits for its place.
    readers = [connect(g.servers[n], "app") for n in others]
    for i in range(50):
        q(w, "INSERT INTO t VALUES (%d, 'waited')" % (5000 + i))
        place = q(w, "SELECT pg_current_wal_lsn()")[0][0]
        for c in readers:
            check(q(c, "WAIT FOR LSN '%s' WITH (TIMEOUT '20s')" % place) == [["success"]], "WAIT FOR LSN")
            check(q(c, "SELECT count(*) FROM t WHERE id = %d" % (5000 + i)) == [["1"]], "row %d after its place" % i)
    # The same without a place, by the setting; a driver's batch too, which is a transaction of its own.
    for c in readers:
        q(c, "SET follower_reads = fresh")
    for i in range(50):
        q(w, "INSERT INTO t VALUES (%d, 'fresh')" % (6000 + i))
        for c in readers:
            check(q(c, "SELECT count(*) FROM t WHERE id = %d" % (6000 + i)) == [["1"]], "row %d is fresh" % i)
    # A transaction has one snapshot, that of its beginning, a batch's too: what is waited for in it would not be seen, and that is said.
    for i in range(20):
        q(w, "INSERT INTO t VALUES (%d, 'batch')" % (6100 + i))
        place = q(w, "SELECT pg_current_wal_lsn()")[0][0]
        for c in readers:
            q(c, "SET follower_reads = old")
            count = "SELECT count(*) FROM t WHERE id = %d" % (6100 + i)
            check(q(c, "WAIT FOR LSN '%s'; %s" % (place, count))[-1] == ["1"], "WAIT FOR LSN first in a batch, row %d" % i)
            refused(c, "SELECT 1; WAIT FOR LSN '%s'; %s" % (place, count), "25001", "WAIT FOR cannot run inside a transaction block")
            refused(c, "SET follower_reads = fresh; " + count, "25001", "must be set before the transaction begins")
            check(q(c, "SHOW follower_reads") == [["old"]], "a refused SET leaves the setting")
            q(c, "BEGIN")
            refused(c, "SET LOCAL follower_reads = fresh", "25001", "must be set before the transaction begins")
            q(c, "ROLLBACK")
            q(c, "SET follower_reads = fresh")
            q(c, "BEGIN")
            q(c, "SET LOCAL follower_reads = fresh")
            check(q(c, count) == [["1"]], "a transaction's snapshot is fresh")
            q(c, "COMMIT")
    q(w, "BEGIN; SET LOCAL follower_reads = fresh; COMMIT")      # one that leads reads nothing old
    q(w, "CREATE TABLE just_made AS SELECT 7 AS a")
    for c in readers:
        check(q(c, "SELECT count(*) FROM t; SELECT a FROM just_made") == [["7"]], "a relation that was just made")
    q(w, "CREATE ROLE just_made; GRANT SELECT ON just_made TO just_made")
    for c in readers:
        check(q(c, "SELECT has_table_privilege('just_made', 'just_made', 'select')") == [["t"]], "a role that was just made")
        q(c, "RESET follower_reads")
    q(w, "DROP TABLE just_made; DROP ROLE just_made")
    q(w, "DELETE FROM t WHERE id >= 5000")
    for c in readers:
        e = refused(c, "WAIT FOR LSN 'FFFFFFFF/0' WITH (TIMEOUT 50)", "57014", "timed out while waiting")
        c.terminate()
    rows = ask(g.servers[others[0]], "SELECT entry > 0, behind BETWEEN 0 AND 20000 FROM msql_copies")
    check(rows == [["t", "t"]] * 4, "entry and behind: %s" % rows)
    rows = ask(g.servers[lead], "SELECT entry > 0, behind FROM msql_copies")
    check(rows == [["t", None]] * 4, "entry and behind of the leader: %s" % rows)
    # Roles and what the databases have in the system database.
    q(w, "CREATE ROLE ann LOGIN")
    q(w, "BEGIN; CREATE ROLE bob; CREATE TABLE bobs(a int); GRANT SELECT ON bobs TO bob; COMMIT")
    q(w, "ALTER DATABASE app SET work_mem = '5MB'")
    for n in others:
        g.shows(n, "SELECT string_agg(rolname, ' ' ORDER BY rolname) FROM pg_roles WHERE rolname IN ('ann', 'bob')", [["ann bob"]], "app")
        g.shows(n, "SHOW work_mem", [["5MB"]], "app")
        g.shows(n, "SELECT has_table_privilege('bob', 'bobs', 'select')", [["t"]], "app")
        c = Client(g.servers[n].port, user="ann", params={"database": "app"})
        check(q(c, "SELECT current_user") == [["ann"]], "a new role logs in on a follower")
        refused(c, "ALTER ROLE ann NOLOGIN", "25006")
        c.terminate()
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
    check([r[0] for r in rows] == ["app", "other", "postgres", None], "msql_copies: %s" % rows)
    w.terminate()


COMPARED = "SELECT min(compared_at) > %s, min(same), max(differ) FROM msql_copies"


# All servers add up their copies, and have the same (docs/copies-compared-design.md, 6).
def compared(g):
    lead = g.leader("app")
    c = connect(g.servers[lead], "app")
    said = q(c, "SELECT msql_compare('app')")[0][0]
    check("adds up database app as after transaction" in said, "msql_compare(): %s" % said)
    for n in g.live():
        g.shows(n, "SELECT same, differ, now() - compared < interval '1 minute' FROM msql_copies WHERE datname = 'app'", [["3", "0", "t"]])
        check(ask(g.servers[n], "SELECT count(*) FROM msql_copies WHERE datname IS DISTINCT FROM 'app' AND compared IS NOT NULL") == [["0"]], "only app was compared")
    said = q(c, "SELECT msql_compare()")[0][0]
    check(said.count("as after transaction") == 4 and "the system database" in said, "msql_compare() of all: %s" % said)
    for n in g.live():
        g.shows(n, COMPARED % 0, [["t", "3", "0"]])
    refused(c, "SELECT msql_compare('nothing')", "3D000", 'database "nothing" does not exist')
    q(c, "BEGIN")
    refused(c, "SELECT msql_compare('app')", "25001", "cannot run inside a transaction block")
    q(c, "ROLLBACK")
    q(c, "CREATE ROLE compares LOGIN")
    q(c, "SET ROLE compares")
    refused(c, "SELECT msql_compare('app')", "42501", "permission denied for function msql_compare")
    q(c, "RESET ROLE")
    q(c, "DROP ROLE compares")
    c.terminate()
    other = connect(g.servers[g.followers("app")[0]], "app")
    refused(other, "SELECT msql_compare('app')", "25006", "this server does not lead them")
    other.terminate()


# By themselves, each time that so many days have gone.
def compared_often():
    g = Group("often")
    for n in g.dirs:
        g.start_as(n, "--compare-every", "0.000005")
    g.leader("app")
    for after in (0, 10):
        was = [int(x[0]) for x in [ask(g.servers[n], "SELECT coalesce(min(compared_at), 0) FROM msql_copies")[0] for n in g.dirs]] if after else [0, 0, 0]
        for n, at in zip(g.dirs, was):
            g.shows(n, COMPARED % at, [["t", "3", "0"]])
    g.stop()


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


DATABASES = "SELECT string_agg(datname, ' ' ORDER BY datname) FROM pg_database WHERE datname NOT LIKE 'template%'"


# CREATE, DROP and ALTER DATABASE .. RENAME (docs/msqld-copies-design.md, 16).
def databases(g):
    lead = g.leader("app")
    others = [n for n in g.live() if n != lead]
    s = g.servers[lead]
    c = connect(s)
    # Whoever waits for the place of a statement on databases sees at once what it did.
    def listed(name, gone=None):
        place = q(c, "SELECT pg_current_wal_lsn()")[0][0]
        for n in others:
            f = connect(g.servers[n])
            q(f, "WAIT FOR LSN '%s' WITH (TIMEOUT '20s')" % place)
            check(q(f, "SELECT datname FROM pg_database WHERE datname IN ('%s', '%s')" % (name, gone or name)) == [[name]], "%s is listed on server %d" % (name, n))
            f.terminate()

    q(c, "CREATE ROLE owner_d LOGIN")
    q(c, "CREATE DATABASE made OWNER owner_d")
    m = connect(s, "made")
    q(m, "CREATE TABLE t(a int PRIMARY KEY, s text); INSERT INTO t SELECT i, 'x' FROM generate_series(1, 300) i")
    q(m, "CREATE SEQUENCE sq; SELECT nextval('sq')")
    refused(c, "CREATE DATABASE made", "42P04")
    refused(c, "CREATE DATABASE two TEMPLATE made", "55006")
    m.terminate()
    q(c, "CREATE DATABASE two TEMPLATE made")
    listed("two")
    m = connect(s, "two")
    q(m, "INSERT INTO t VALUES (301, 'two'); CREATE INDEX ON t (s); SELECT nextval('sq')")
    q(connect(s, "made"), "INSERT INTO t VALUES (301, 'made')")
    for n in others:
        g.shows(n, "SELECT count(*), max(s) FROM t", [["301", "x"]], "made")
        g.shows(n, "SELECT s FROM t WHERE a = 301", [["two"]], "two")
        g.shows(n, "SELECT s FROM t WHERE a = 301", [["made"]], "made")
        g.shows(n, "SELECT last_value FROM sq", [["2"]], "two")
        check(ask(g.servers[n], "SELECT pg_get_userbyid(datdba) FROM pg_database WHERE datname = 'made'") == [["owner_d"]], "the owner on server %d" % n)
        f = connect(g.servers[n])
        for sql in ("CREATE DATABASE no", "DROP DATABASE made", "DROP DATABASE made WITH (FORCE)", "ALTER DATABASE made RENAME TO no"):
            refused(f, sql, "25006")
        f.terminate()
    # A session on another server does not hold up a DROP, nor a RENAME, and is told why it ends.
    m.terminate()
    watch = connect(g.servers[others[0]], "two")
    q(c, "ALTER DATABASE two RENAME TO deux")
    listed("deux", "two")
    err = {}
    try:
        while True:
            t, b = watch.recv()
            if t == b"E":
                err = Client.fields(b)
    except (EOFError, OSError):
        pass
    check(err.get("C") == "57P01" and "another name" in err.get("M", ""), "a session of a database that got another name: %s" % err)
    for n in g.live():
        g.shows(n, "SELECT s FROM t WHERE a = 301", [["two"]], "deux")
    q(connect(s, "deux"), "INSERT INTO t VALUES (302, 'deux')")
    for n in g.live():
        g.shows(n, "SELECT s FROM t WHERE a = 302", [["deux"]], "deux")
    held = connect(s, "deux")
    refused(c, "DROP DATABASE deux", "55006")
    q(c, "DROP DATABASE deux WITH (FORCE)")
    for n in g.live():
        g.shows(n, DATABASES, [["app made other postgres"]])
        soon("the file of a dropped database is gone on server %d" % n, lambda: not os.path.exists(os.path.join(g.dirs[n], "deux.mdb")), 10)
    # The next leader goes on, and a server that was away does what it missed.
    s.kill()
    after = g.leader("app")
    c = connect(g.servers[after])
    q(c, "CREATE DATABASE away TEMPLATE made")
    q(connect(g.servers[after], "away"), "INSERT INTO t VALUES (400, 'away')")
    q(c, "ALTER DATABASE other RENAME TO autre")
    q(c, "CREATE DATABASE short")
    q(c, "DROP DATABASE short")
    g.start(lead)
    g.shows(lead, DATABASES, [["app autre away made postgres"]])
    g.shows(lead, "SELECT s FROM t WHERE a = 400", [["away"]], "away")
    check(ask(g.servers[lead], "SELECT count(*) FROM msql_copies WHERE why IS NOT NULL") == [["0"]], "nothing has stopped")


# RD6: a statement on a database is done or not, whenever servers are killed. Each database has a row with its number.
def databases_killed(g, seconds):
    ends = threading.Event()
    names, maybe = {}, set()        # name: number; what nobody knows

    def works():
        n = 0
        while not ends.is_set():
            c = None
            for s in list(g.live().values()):
                try:
                    c = connect(s)
                    if ask(s, "SELECT count(*) FROM msql_copies WHERE state = 'leads' AND datname IS NULL") == [["1"]]:
                        break
                except (PgError, OSError, EOFError):
                    pass
                c = None
            if not c:
                time.sleep(0.02)
                continue
            n += 1
            known = sorted(k for k in names if k not in maybe)
            # Not too many: a server that starts opens them all, and more would come meanwhile than it opens.
            if (n % 4 == 0 or len(known) > 20) and known:
                what, name = "drop", known[0]
                sql = "DROP DATABASE %s WITH (FORCE)" % name
            elif n % 4 == 2 and known:
                what, name = "rename", known[-1]
                sql = "ALTER DATABASE %s RENAME TO r%d" % (name, n)
            else:
                what, name = "make", "d%d" % n
                sql = "CREATE DATABASE %s%s" % (name, " TEMPLATE made" if n % 2 else "")
            touched = {name, "r%d" % n} if what == "rename" else {name}
            try:
                res, err = c.query(sql)
                code = err.code if err else None
            except (OSError, EOFError):
                code = "40003"
            if code is None:
                if what == "drop":
                    del names[name]
                elif what == "rename":
                    names["r%d" % n] = names.pop(name)
                else:
                    names[name] = n
            elif code in ("40003", "57P01", "58030"):
                maybe.update(touched)
            done.append((what, code))
    done = []
    t = threading.Thread(target=works, daemon=True)
    t.start()
    till = time.time() + seconds
    i = leaders = 0
    # A slow build starts for seconds, and a busy disk takes most of a second for a statement.
    while time.time() < till or leaders < 6 or (sum(code is None for _, code in list(done)) < 6 and time.time() < till + 60):
        time.sleep(0.3 + 0.13 * (i % 5))
        i += 1
        # Every other time the one that leads.
        n = g.leader() if i % 2 else sorted(g.live())[i // 2 % 3]
        leaders += i % 2
        g.servers[n].kill()
        time.sleep(0.05 * (i % 4))
        g.start(n)
    ends.set()
    t.join()
    lead = g.leader("app")
    ask(g.servers[lead], "CREATE ROLE after_all")       # all that was confirmed before is done where this is seen
    # A database that a statement was about is on the list a moment after the statement is done (docs/replica-reads-design.md, 11). So may be one of
    # which nobody knows, and the leader's list is asked for each time: one that was taken before is not what the others come to.
    shown = {}

    def settled():
        shown.clear()
        shown["leader"] = there = set(ask(g.servers[lead], DATABASES)[0][0].split())
        for n in g.live():
            shown[n] = set(ask(g.servers[n], DATABASES)[0][0].split())
            shown["files of %d" % n] = {f[:-4] for f in os.listdir(g.dirs[n]) if f.endswith(".mdb")}
        return all(x == there for x in shown.values()) and all(name in there or name in maybe for name in names)
    soon(lambda: "all servers show all databases %s, and have their files; not known are %s: %s" % (sorted(names), sorted(maybe), shown), settled)
    for name in shown["leader"] - {"app", "autre", "away", "made", "postgres"}:
        check(name in names or name in maybe, "database %s is not to be there" % name)
    for n in g.live():
        g.shows(n, "SELECT count(*) FROM msql_copies WHERE why IS NOT NULL", [["0"]])
    good = [w for w, code in done if code is None]
    check(len(good) > 5, "statements that were done: %s" % done[:20])
    others = {}
    for _, code in done:
        if code:
            others[code] = others.get(code, 0) + 1
    check(leaders > 5, "leaders that were killed: %d" % leaders)
    print("databases: %d statements, %d done, others %s; %d kills, %d of the leader" % (len(done), len(good), others, i, leaders))


# All servers were killed when they had done a DROP DATABASE and their states' files did not say so yet. None of them lacks a database after that: a
# server that does can't lead, and nobody would.
def dropped_by_all(g):
    g.whole()
    c = connect(g.servers[g.leader()])
    before = ask(g.servers[g.leader()], DATABASES)
    q(c, "CREATE DATABASE doomed")
    q(c, "CREATE DATABASE doomed2")
    paths = lambda n: [os.path.join(g.dirs[n], f) for f in (os.path.join("global", "group.state"), "doomed.mdb", "doomed2.mdb")]
    for n in g.live():
        soon("server %d has said that it has the databases" % n, lambda: "name" in open(paths(n)[0]).read() and all(
            " %s\n" % name in open(paths(n)[0]).read() for name in ("doomed", "doomed2")))
        for p in paths(n):
            shutil.copyfile(p, p + ".was")
    q(c, "DROP DATABASE doomed")
    q(c, "DROP DATABASE doomed2")
    q(c, "CREATE DATABASE doomed")
    for n in g.live():
        g.shows(n, "SELECT count(*) FROM pg_database WHERE datname LIKE 'doomed%'", [["1"]])
        soon("no files of dropped databases on server %d" % n, lambda: not [f for f in os.listdir(g.dirs[n]) if f.endswith(".dropped")], 10)
    q(c, "DROP DATABASE doomed")
    c.terminate()
    for n in list(g.live()):
        g.servers[n].kill()
    for n in g.dirs:
        state, one, two = paths(n)
        os.replace(state + ".was", state)
        os.replace(one + ".was", one + ".dropped")
        os.replace(two + ".was", two + ".dropped")
    g.start(1, 2, 3)
    g.leader("app")
    for n in g.live():
        g.shows(n, DATABASES, before)
        g.shows(n, "SELECT count(*) FROM msql_copies WHERE why IS NOT NULL", [["0"]])
        soon("no files of dropped databases on server %d again" % n, lambda: not [f for f in os.listdir(g.dirs[n]) if "doomed" in f], 10)


# Files that a server lacks, or that nobody can read any more, come from the server that leads; and so does all that its log has no more.
def given(g):
    g.whole()
    lead = g.leader("app")
    n, m = [x for x in g.live() if x != lead]
    s = g.servers[n]
    c = connect(g.servers[lead], "app")
    q(c, "CREATE TABLE big(a int PRIMARY KEY, s text)")
    g.shows(n, "SELECT count(*) FROM big", [["0"]], "app")

    for name in ("one", "two"):
        q(c, "CREATE DATABASE " + name)
        ask(g.servers[lead], "CREATE TABLE %s(a int)" % name, name)
    q(c, "CREATE DATABASE stale TEMPLATE one")
    g.shows(n, "SELECT count(*) FROM one", [["0"]], "stale")

    # Away while more is written than the log keeps; databases and roles come and go.
    s.stop()
    # Neither database has had a transaction. That server is not to take the one that it has for the new one.
    q(c, "DROP DATABASE stale")
    q(c, "CREATE DATABASE anew TEMPLATE two")
    had = int(ask(g.servers[lead], "SELECT confirmed FROM msql_group WHERE here")[0][0])
    for i in range(12):
        q(c, "INSERT INTO big SELECT %d + i, repeat(md5(i::text), 10) FROM generate_series(1, 1000) i" % (i * 1000))
    q(c, "CREATE ROLE late LOGIN PASSWORD 'x'")
    q(c, "CREATE DATABASE late OWNER late")
    q(c, "CREATE DATABASE gone")
    q(c, "DROP DATABASE gone")
    q(connect(g.servers[lead], "late"), "CREATE TABLE t(a int); INSERT INTO t VALUES (7)")
    want = ask(g.servers[lead], DATABASES)
    q(c, "CREATE TABLE more(a int)")

    # The log loses its beginning with a write. `kept` is the first entry that it has, and that server needs the one after `had`.
    def lost():
        q(c, "INSERT INTO more VALUES (1)")
        return int(ask(g.servers[lead], "SELECT kept FROM msql_group WHERE here")[0][0]) > had + 1
    soon("the log has lost what that server lacks", lost)
    g.start(n)
    s = g.servers[n]
    g.shows(n, "SELECT count(*), sum(length(s)) FROM big", [["12000", str(12000 * 320)]], "app")
    g.shows(n, "SELECT a FROM t", [["7"]], "late")
    g.shows(n, "SELECT relname FROM pg_class WHERE relname IN ('one', 'two')", [["two"]], "anew")
    g.shows(n, DATABASES, want)
    check(ask(s, "SELECT rolcanlogin FROM pg_roles WHERE rolname = 'late'") == [["t"]], "a role that was made meanwhile")
    check("the state of another server came" in s.said(), "a state came: " + s.said())
    q(c, "INSERT INTO big VALUES (0, 'after')")
    g.shows(n, "SELECT s FROM big WHERE a = 0", [["after"]], "app")

    # A file that is gone, and one that is damaged: only these come.
    for spoil in (lambda p: os.remove(p), lambda p: open(p, "r+b").write(os.urandom(1 << 20))):
        g.whole()
        s.stop()
        spoil(os.path.join(g.dirs[n], "app.mdb"))
        q(c, "INSERT INTO big SELECT coalesce(max(a), 0) + 1, 'more' FROM big")
        g.start(n)
        s = g.servers[n]
        # Till it comes the server says that it lacks the database, and never that there is none.
        said = set()

        def comes():
            try:
                connect(s, "app").terminate()
                return True
            except PgError as e:
                said.add(str(e))
            try:
                said.update(state for state, in ask(s, "SELECT coalesce((SELECT state FROM msql_copies WHERE datname = 'app'), 'nothing')"))
            except PgError:         # nor does it lack the others
                pass
        soon("the database comes", comes)
        check(said, "the database is gone at first")
        check(not any("does not exist" in x or x == "nothing" for x in said), "a database that is not here: %s" % said)
        rows = ask(g.servers[lead], "SELECT count(*), max(a) FROM big", "app")
        g.shows(n, "SELECT count(*), max(a) FROM big", rows, "app")
        g.shows(n, "SELECT count(*) FROM msql_copies WHERE state <> 'follows'", [["0"]])
    c.terminate()
    # It leads like the others.
    g.whole()
    g.servers[lead].stop()
    now = g.leader("app")
    q(connect(g.servers[now], "app"), "INSERT INTO big VALUES (-1, 'next')")
    g.start(lead)
    for x in (lead, n, m):
        g.shows(x, "SELECT s FROM big WHERE a = -1", [["next"]], "app")
    q(connect(g.servers[g.leader("late")], "late"), "INSERT INTO t VALUES (8)")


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


# Nobody reads less than anybody was told of or saw before, on the leader and with follower_reads = fresh on the others (RL14, RL15, RL17),
# while servers stand still for a while.
def seen_by_all(g, seconds):
    lead = g.leader("app")
    c = connect(g.servers[lead], "app")
    q(c, "CREATE TABLE seen(id int PRIMARY KEY, v bigint)")
    q(c, "INSERT INTO seen SELECT x, 0 FROM generate_series(0, 2) x")
    c.terminate()
    floor, lock, less, reads, writes = [0] * 3, threading.Lock(), [], [0] * 4, [0] * 3
    till = time.time() + seconds

    def session(n):
        c = connect(g.servers[n], "app")
        q(c, "SET follower_reads = fresh")
        q(c, "SET statement_timeout = '5s'")
        return c

    def told(k, v):
        with lock:
            floor[k] = max(floor[k], v)

    def writer(k):
        c, n, i = None, lead, 0
        while time.time() < till:
            i += 1
            try:
                c = c or session(n)
                _, err = c.query("UPDATE seen SET v = %d WHERE id = %d" % (i, k))
            except (PgError, OSError, EOFError):
                c, err = None, True
            if err is None:
                told(k, i)
                writes[k] += 1
                continue
            if c:
                c.terminate()
            c, n = None, n % 3 + 1
            time.sleep(0.01)

    def reader(n):
        c = None
        while time.time() < till:
            with lock:
                before = list(floor)
            try:
                c = c or session(n)
                res, err = c.query("SELECT v FROM seen ORDER BY id")
            except (PgError, OSError, EOFError):
                c, err = None, True
            if err is not None:
                time.sleep(0.01)
                continue
            now = [int(v) for v, in rows_of(res)]
            if any(a < b for a, b in zip(now, before)):
                less.append((n, before, now))
            for k, v in enumerate(now):
                told(k, v)
            reads[n] += 1

    all = [threading.Thread(target=writer, args=(k,)) for k in range(3)] + [threading.Thread(target=reader, args=(n,)) for n in (1, 2, 3, 1, 2, 3)]
    for t in all:
        t.start()
    time.sleep(seconds / 4)
    k = 0
    while time.time() < till - 3:
        p = g.servers[k % 3 + 1].p
        p.send_signal(signal.SIGSTOP)
        time.sleep((0.3, 1.5, 0.05, 0.95)[k % 4])
        p.send_signal(signal.SIGCONT)
        time.sleep(0.3)
        k += 1
    for t in all:
        t.join()
    print("seen_by_all: %d writes, reads %s, %d servers stood still" % (sum(writes), reads[1:], k))
    check(not less, "%d reads showed less than was seen before, as %s" % (len(less), less[:3]))
    check(sum(writes) > 100 and min(reads[1:]) > 100, "too little was done: %s, %s" % (writes, reads))


# Sessions that are there when the lead goes.
def watched(g):
    lead = g.leader("app")
    s = g.servers[lead]
    ear, writer, reader = connect(s, "app"), connect(s, "app"), connect(s, "app")
    q(ear, "LISTEN x")
    q(writer, "BEGIN")
    q(writer, "INSERT INTO t VALUES (3001, 'never')")
    q(reader, "PREPARE r AS SELECT pg_is_in_recovery(), (SELECT count(*) FROM t WHERE id = 3002)")
    check(q(reader, "EXECUTE r") == [["f", "0"]], "a plan on the leader")
    # The others hear nothing of it while it stands still, and elect one of them.
    s.p.send_signal(signal.SIGSTOP)
    others = {n: x for n, x in g.live().items() if n != lead}
    soon("another one leads", lambda: any(ask(x, "SELECT state FROM msql_copies WHERE datname = 'app'") == [["leads"]] for x in others.values()))
    new = next(x for x in others.values() if ask(x, "SELECT state FROM msql_copies WHERE datname = 'app'") == [["leads"]])
    c = connect(new, "app")
    q(c, "INSERT INTO t VALUES (3002, 'new')")
    c.terminate()
    s.p.send_signal(signal.SIGCONT)
    # It wakes up as the leader, and does not show what is old as if it were one.
    lost = []

    def follows():
        res, err = reader.query("EXECUTE r")
        if err:
            lost.append(err.fields)
            return False
        r = rows_of(res)
        check(r[0][0] == "t" or r[0][1] == "1", "a server that led shows an old state: %s" % r)
        return r == [["t", "1"]]
    soon("it follows", follows)
    check([e.get("C") for e in lost] in ([], ["40001"]), "the first statement after the lead is refused at most, and only that: %s" % lost)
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
        g.shows(n, "SELECT count(*) FROM t WHERE id = 3002", [["1"]], "app")


# GL-b: the files at a start, other ones while the servers work, and those that end.
def renewed():
    g = Group("r")
    at = lambda f: os.path.join(g.pki.at, f)

    # What the others would refuse is said at the start, before anybody is asked.
    def bad(words, *args, n=1):
        ways = dict(zip(*[iter(g.ways(n))] * 2))
        ways.update(zip(*[iter(args)] * 2))
        code, said = one_line("--data", g.dirs[n], *[x for kv in ways.items() for x in kv])
        check(code == 1 and words in said, "%s: \"%s\" wanted, was %s %s" % (args, words, code, said))

    def other(base, **what):
        names = what.pop("names", "DNS:db1.lab")
        what.pop("by", g.pki).sign(base, names, **what)
        return "--copies-cert", at(base + ".crt"), "--copies-key", at(base + ".key")
    strangers = Authority(g.pki.at, "strangers")
    bad("certificate has expired", *other("x1", till=-60))
    bad("extendedKeyUsage = serverAuth,clientAuth", *other("x2", uses="serverAuth"))
    bad("extendedKeyUsage = serverAuth,clientAuth", *other("x3", uses="clientAuth"))
    bad("would refuse the certificate", *other("x4", by=strangers))
    bad("it is of DNS:db2.lab, and this server, 1, has the name \"db1.lab\"", *other("x5", names="DNS:db2.lab"))
    bad("nowhere.key", "--copies-key", at("nowhere.key"))
    bad("db2.key", "--copies-key", at("db2.key"))
    bad("nowhere.crt", "--copies-ca", at("nowhere.crt"))
    code, said = one_line("--data", g.dirs[1], "--move", "2=" + g.addresses[2].replace("db2.lab", "DB1.lab"))
    check(code == 1 and "servers 1 and 2 would have one address or one name" in said, "one name for two: %s" % said)
    os.chmod(at("db1.key"), 0o644)
    bad("others can read the key")
    os.chmod(at("db1.key"), 0o600)

    g.start(1, 2, 3)
    g.leader("app")
    until = "SELECT certificate_until FROM msql_group ORDER BY server"
    shown = lambda: [[g.ends[n]] for n in (1, 2, 3)]
    for n in g.dirs:
        g.shows(n, "SET timezone = 'UTC'; " + until, shown())

    lead = g.leader("app")
    ask(g.servers[lead], "CREATE TABLE w(a int PRIMARY KEY)", "app")
    term = ask(g.servers[lead], "SELECT term FROM msql_group WHERE here")
    ends, wrote, wrong = threading.Event(), [0], []

    def writes():
        c = connect(g.servers[lead], "app")
        while not ends.is_set():
            _, err = c.query("INSERT INTO w VALUES (%d)" % (wrote[0] + 1))
            if err:
                wrong.append(err.fields)
                return
            wrote[0] += 1
        c.terminate()
    writer = threading.Thread(target=writes, daemon=True)
    writer.start()

    def anew(n, by=None, words="were read again", **what):
        had = g.servers[n].said().count(words)
        ends_ = (by or g.pki).sign("db%d" % n, what.pop("names", "DNS:db%d.lab" % n), **what)
        if n % 2:
            g.servers[n].p.send_signal(signal.SIGHUP)
        else:
            check(ask(g.servers[n], "SELECT pg_reload_conf()") == [["t"]], "pg_reload_conf()")
        soon("server %d says: %s" % (n, words), lambda: g.servers[n].said().count(words) > had)
        return ends_

    def reads_again(n):
        had = g.servers[n].said().count("were read again")
        g.servers[n].p.send_signal(signal.SIGHUP)
        soon("server %d reads its files again" % n, lambda: g.servers[n].said().count("were read again") > had)
    for hours in (30, 31):
        for n in g.dirs:
            g.ends[n] = anew(n, till=hours * 3600)
            check(ask(g.servers[n], "SET timezone = 'UTC'; SELECT certificate_until FROM msql_group WHERE here") == [[g.ends[n]]], "the new one is shown")
    # What is wrong is said, and nothing changes.
    for what, words in (({"till": -5}, "certificate has expired"), ({"names": "DNS:db9.lab"}, "it is of DNS:db9.lab"), ({"uses": "serverAuth"}, "extendedKeyUsage")):
        for n in (1, 2):
            anew(n, words="the group's certificates stay as they were", **what)
            check(words in g.servers[n].said(), "%s: %s" % (words, g.servers[n].said()[-500:]))
            check(ask(g.servers[n], "SET timezone = 'UTC'; SELECT certificate_until FROM msql_group WHERE here") == [[g.ends[n]]], "the old one is shown")

    # Another authority: believed beside the old one, then it signs, then the old one goes.
    fresh = Authority(g.pki.at, "fresh")

    def believe(*who):
        with open(g.believed + ".new", "w") as f:
            f.write("".join(open(a.file).read() for a in who))
        os.replace(g.believed + ".new", g.believed)
    # Servers 1 and 2 have files that are wrong; they come back with the next ones.
    believe(g.pki, fresh)
    for n in (1, 2):
        g.ends[n] = anew(n)
    reads_again(3)
    for n in g.dirs:
        g.ends[n] = anew(n, by=fresh)
    believe(fresh)
    for n in g.dirs:
        reads_again(n)
    n = wrote[0]
    soon("the writer goes on", lambda: wrote[0] > n + 20)
    check(ask(g.servers[lead], "SELECT term FROM msql_group WHERE here") == term, "nobody was elected meanwhile")
    check(not wrong, "no write failed: %s" % wrong)

    # One is killed and back. The others find it by the new files, and it is heard within the silence.
    other_ = [x for x in g.dirs if x != lead][0]
    g.servers[other_].kill()
    n = wrote[0]
    soon("two of three write", lambda: wrote[0] > n + 20)
    began = time.time()
    g.start(other_)
    starts = time.time() - began            # with a sanitizer this is most of a minute
    g.shows(lead, "SELECT count(*) FROM msql_group WHERE connected", [["3"]])
    of_one = "SET timezone = 'UTC'; SELECT certificate_until FROM msql_group WHERE server = %d" % other_
    for n in g.dirs:                # of the connections that were there all the time it is looked up in 10 minutes
        g.shows(n, of_one, [[g.ends[other_]]])

    # Ends in some seconds: it is said once by each, connections outlive it, and the others see the next one without being told.
    check(all("for the group ends" not in s.said() for s in g.servers.values()), "nothing ends soon so far")
    g.servers[other_].stop()
    life = 9 + int(2 * starts)
    g.ends[other_] = fresh.sign("db%d" % other_, "DNS:db%d.lab" % other_, till=life)
    gone = time.time() + life
    g.start(other_)
    of_it = lambda n: "the certificate of %s for the group" % ("this server" if n == other_ else "server %d" % other_)
    for n in g.dirs:
        soon("server %d says that it ends" % n, lambda: of_it(n) + " ends" in g.servers[n].said())
    time.sleep(max(0, gone - time.time()) + 2)
    n = wrote[0]
    soon("the writer goes on after the end", lambda: wrote[0] > n + 20)
    g.shows(other_, "SELECT count(*) >= %d FROM w" % n, [["t"]], "app")
    for n in g.dirs:
        check(ask(g.servers[n], "SELECT count(*) FROM msql_group WHERE connected") == [["3"]], "still connected after the end")
        said = g.servers[n].said()
        check(said.count(of_it(n) + " ends") == 1 and said.count(of_it(n) + " has ended") == 1, "said once, and when it ends: %s" % said)
    g.ends[other_] = anew(other_, by=fresh)
    for n in g.dirs:
        g.shows(n, of_one, [[g.ends[other_]]])
    ends.set()
    writer.join()
    check(not wrong, "no write failed: %s" % wrong)
    for n in g.dirs:
        g.shows(n, "SELECT count(*) FROM w", [[str(wrote[0])]], "app")

    # One that says of itself what the others do not: for them it is nobody, and the two go on.
    g.servers[other_].stop()
    fresh.sign("db%d" % other_, "DNS:liar.lab")
    def named_so(address):
        code, said = one_line("--data", g.dirs[other_], "--move", "%d=%s" % (other_, address))
        check(code == 0 and "server %d is at %s now" % (other_, address) in said, "--move: %s" % said)
    named_so(g.addresses[other_].replace("db%d.lab" % other_, "liar.lab"))
    g.start(other_)
    soon("the others refuse it", lambda: "and this one is of DNS:liar.lab" in g.servers[other_].said())
    ask(g.servers[g.leader("app")], "INSERT INTO w VALUES (-1)", "app")
    check(ask(g.servers[other_], "SELECT count(*) FROM msql_group WHERE connected AND NOT here") == [["0"]], "nobody is connected to a liar")
    check(ask(g.servers[other_], "SELECT count(*) FROM w WHERE a = -1", "app") == [["0"]], "a liar gets nothing")
    g.servers[other_].stop()
    named_so(g.addresses[other_])
    g.ends[other_] = fresh.sign("db%d" % other_, "DNS:db%d.lab" % other_)
    g.start(other_)
    g.shows(other_, "SELECT count(*) FROM w WHERE a = -1", [["1"]], "app")
    g.stop()
    print("renewed: %d writes" % wrote[0])


# GL-c: the name of a server that nobody knows yet, servers that move while clients write, and a server of names that is gone.
def named():
    known = {}

    def names(**what):
        known.update(what)
        with open(HOSTS + ".new", "w") as f:
            f.write("".join("%s.lab %s\n" % kv for kv in known.items()))
        os.replace(HOSTS + ".new", HOSTS)
    names(db1="127.0.0.1", db2="127.0.0.2", db3="127.0.0.3")
    g = Group("n", listens={2: "127.0.0.2", 3: "127.0.0.3"})            # the first one listens at all
    names(db3="")
    g.start(1, 2, 3)
    connected = [["3"]]
    of_all = "SELECT count(*) FROM msql_group WHERE connected"
    for n in (1, 2):
        g.shows(n, of_all, [["2"]])
        soon("server %d says what it does not know" % n, lambda: "the name \"db3.lab\" is not known" in g.servers[n].said())
    time.sleep(3)
    check(all(g.servers[n].said().count("is not known") == 1 for n in (1, 2)), "said once: %s" % g.servers[1].said())
    names(db3="127.0.0.3")
    for n in g.dirs:
        g.shows(n, of_all, connected)
    check(ask(g.servers[1], "SELECT split_part(address, ':', 1) FROM msql_group ORDER BY server") == [["db1.lab"], ["db2.lab"], ["db3.lab"]], "the names are shown")

    ask(g.servers[g.leader("app")], "CREATE TABLE w(a int PRIMARY KEY)", "app")
    ends, told, tried = threading.Event(), set(), [0]

    def writes():
        c = None
        while not ends.is_set():
            tried[0] += 1
            try:
                if c is None:
                    c = connect(g.servers[g.leader("app")], "app")
                _, err = c.query("INSERT INTO w VALUES (%d)" % tried[0])
                if err is None:
                    told.add(tried[0])
                    continue
            except (PgError, OSError, EOFError):
                pass
            c = None
            time.sleep(0.05)
        if c:
            c.terminate()
    writer = threading.Thread(target=writes, daemon=True)
    writer.start()

    def goes_on(what):
        n = len(told)
        soon(what, lambda: len(told) > n + 20)
    goes_on("the writer begins")
    # A server moves, asked to stop or not; whoever leads, and each of the three.
    for round_ in range(4):
        n = g.leader("app") if round_ % 2 else g.followers("app")[0]
        (g.servers[n].kill if round_ >= 2 else g.servers[n].stop)()
        goes_on("two of three write")
        for m in g.dirs:
            if m != n:              # a killed one is missed after 3 seconds
                g.shows(m, of_all, [["2"]])
        to = "127.0.%d.%d" % (round_ + 1, n)
        names(**{"db%d" % n: to})
        g.listens[n] = to
        g.start(n)
        for m in g.dirs:
            g.shows(m, of_all, connected)
        goes_on("all three write")
        g.whole()
    # Nobody answers where a name is. Who was somewhere is found there, and nobody waits for the answer at a stop.
    n, *_ = g.followers("app")
    others = [m for m in g.dirs if m != n]
    names(**{"db%d" % m: "silent" for m in g.dirs})
    g.servers[n].kill()
    for m in others:
        g.shows(m, of_all, [["2"]])
    g.start(n)
    for m in others:
        g.shows(m, of_all, connected)
        soon("it is said", lambda m=m: "nobody says yet where \"db%d.lab\" is" % n in g.servers[m].said())
    goes_on("all three write, and names are not known")
    for m in (n, others[0]):
        began = time.time()
        g.servers[m].stop()
        check(time.time() - began < 10, "server %d stops in time though it waits for a name: %.1f s" % (m, time.time() - began))
        g.start(m)
    names(**{"db%d" % m: g.listens.get(m, "127.0.0.1") for m in g.dirs})
    for m in g.dirs:
        g.shows(m, of_all, connected)
    goes_on("all three write again")
    ends.set()
    writer.join()
    for m in g.dirs:
        def has(m=m):
            got = {int(a) for a, in ask(g.servers[m], "SELECT a FROM w", "app")}
            return told <= got
        soon("server %d has what was told" % m, has)
    g.stop()
    print("named: %d told of %d" % (len(told), tried[0]))


def timed(fn, *args):
    t = time.time()
    fn(*args)
    print("%s: %.1f s" % (fn.__name__, time.time() - t), flush=True)


def everything():
    timed(refusals)
    timed(compared_often)
    g = Group("g", databases=("app", "other"))
    old = os.path.join(WORK, "old.mdb")
    shutil.copyfile(os.path.join(g.dirs[1], "app.mdb"), old)
    g.start(1)
    # One of three has what the group begins with, and nobody leads.
    c = connect(g.servers[1])
    check(q(c, "SELECT 1") == [["1"]], "one server of three is read")
    refused(c, "CREATE TABLE no(a int)", "25006", "no server is known to lead now")
    c.terminate()
    g.start(2, 3)
    timed(sessions, g)
    timed(compared, g)
    timed(handed, g)
    timed(watched, g)
    timed(seen_by_all, g, 10)
    timed(killed, g, 8)
    timed(databases, g)
    timed(databases_killed, g, 12)
    timed(dropped_by_all, g)
    timed(given, g)
    ask(g.servers[g.leader("app")], "CREATE TABLE last(a int)", "app")
    g.stop()
    s = Server("--data", g.dirs[2], "--copies", g.copies, "--copy", "2", *g.ways(2), "--domains", "nonsense")
    check(not s.port and s.p.returncode == 2 and "--domains nonsense" in s.said(), "no such domains: exit %s, %s" % (s.p.returncode, s.said()))
    # A file that has less than the server said it had.
    shutil.copyfile(old, os.path.join(g.dirs[1], "app.mdb"))
    s = Server("--data", g.dirs[1], "--copies", g.copies, "--copy", "1", *g.ways(1), "--copies-log", "1")
    check(not s.port and s.p.returncode == 1 and "and had those up to" in s.said(), "an old file: exit %s, %s" % (s.p.returncode, s.said()))


def main():
    shutil.rmtree(WORK, ignore_errors=True)
    os.makedirs(WORK)
    try:
        {"renewed": lambda: timed(renewed), "named": lambda: timed(named)}.get(KIND, everything)()
    finally:
        for s in running:
            if s.there():
                s.p.send_signal(signal.SIGCONT)
                s.kill()
    if failures:
        for f in sorted(os.listdir(WORK)):
            if f.startswith("log"):
                sys.stderr.write("---- %s\n%s" % (f, open(os.path.join(WORK, f)).read()[-6000:]))
        print("%d failures" % len(failures))
        sys.exit(1)
    print("ok")


main()
