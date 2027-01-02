#!/usr/bin/env python3
# Copyright 2027 Ralph Montague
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

# SE-c, SE-d (docs/group-servers-design.md): servers that come to a group of msqld and go, while clients write.
#
#   group_servers_test.py MSQLD WORKDIR replaced | certificates | grows | moves
#
# replaced: machines that are lost, and others in their places. certificates: the same over connections with certificates. grows: a group from one server to
# five and back, and what is refused. moves: servers at other addresses, and a group that is given up.

import os
import shlex
import shutil
import socket
import subprocess
import sys
import threading
import time

MSQLD, WORK, KIND = sys.argv[1:4]
SHIM = os.path.abspath(sys.argv[4]) if len(sys.argv) > 4 and sys.argv[4] else None       # names_shim.cpp
_path = os.path.join(os.path.dirname(os.path.abspath(__file__)), "copies_test.py")
_src = open(_path).read()
_ns = {"__name__": "msqld_group_servers", "__file__": _path}
sys.argv = [_path, MSQLD, WORK, "renewed"]                  # a log for each server
exec(compile(_src[:_src.rindex("\nmain()")], "copies_test.py", "exec"), _ns)
Server, Authority, PgError = _ns["Server"], _ns["Authority"], _ns["PgError"]
connect, q, ask, soon, check, refused, error_of, one_line = (_ns[x] for x in ("connect", "q", "ask", "soon", "check", "refused", "error_of", "one_line"))
running, failures = _ns["running"], _ns["failures"]

ports = set()
began = time.time()


def passed(what):
    print("%6.1f s: %s" % (time.time() - began, what), flush=True)


def free_port():
    while True:
        with socket.socket() as a, socket.socket(type=socket.SOCK_DGRAM) as b:
            a.bind(("127.0.0.1", 0))
            n = a.getsockname()[1]
            try:
                b.bind(("127.0.0.1", n))
            except OSError:
                continue
        if n not in ports:
            ports.add(n)
            return n


class Servers:
    def __init__(self, name, secure=False, setup=()):
        self.name, self.servers, self.at = name, {}, {}
        self.pki = Authority(os.path.join(WORK, name + "_pki"), "group") if secure else None
        s = Server("--data", self.dir(1))
        c = connect(s)
        q(c, "CREATE DATABASE app")
        q(c, "CREATE DATABASE other")
        c.terminate()
        c = connect(s, "app")
        for sql in ("CREATE TABLE w(a int PRIMARY KEY)", "CREATE TABLE b(a int PRIMARY KEY, s text)", *setup):
            q(c, sql)
        c.terminate()
        s.stop()
        code, said = one_line("--data", self.dir(1), "--make-group")
        check(code == 0, "--make-group: " + said)

    def dir(self, n):
        return os.path.join(WORK, "%s_%d" % (self.name, n))

    def address(self, host=None):
        p = free_port()
        return "%s@127.0.0.1:%d" % (host, p) if self.pki else "127.0.0.1:%d" % p

    def ways(self, address):
        if not self.pki:
            return ["--copies-plain"]
        name = address.split("@")[0]
        if not os.path.exists(os.path.join(self.pki.at, name + ".crt")):
            self.pki.sign(name, "DNS:" + name)
        return ["--copies-cert", os.path.join(self.pki.at, name + ".crt"), "--copies-key", os.path.join(self.pki.at, name + ".key"), "--copies-ca", self.pki.file]

    def first(self):
        self.at[1] = self.address("m1.lab")
        self.start(1, "--copies", "1=" + self.at[1], "--copy", "1")

    def start(self, n, *args):
        self.servers[n] = Server("--data", self.dir(n), *self.ways(self.at[n]), "--copies-log", "64", *args)
        check(self.servers[n].port, "server %d starts: %s" % (n, self.servers[n].said()))
        return self.servers[n]

    def live(self):
        return {n: s for n, s in self.servers.items() if s.there()}

    def leader(self):
        def find():
            for n, s in self.live().items():
                try:
                    if ask(s, "SELECT DISTINCT state FROM msql_copies") == [["leads"]]:
                        return n
                except (PgError, OSError, EOFError):
                    pass
        return soon("a server leads", find)

    # A statement on the server that leads, whoever that is by then.
    def on_leader(self, sql, db="postgres"):
        def tries():
            try:
                c = connect(self.servers[self.leader()], db)
            except (PgError, OSError, EOFError):
                return None
            try:
                res, err = c.query(sql)
            except (PgError, OSError, EOFError):
                return None
            # A machine that was there a moment ago counts as one that answers, for 2 seconds.
            if err and (err.fields.get("C") in ("25006", "57P01", "57P03") or "is to be stopped first" in err.fields.get("M", "")):
                return None
            check(err is None, "%s: %s" % (sql, err and err.fields))
            c.terminate()
            return _ns["rows_of"](res) or [[]] if err is None else [[None]]
        return soon(sql, tries)

    # A new server's number, and how it is to be started.
    def called(self, sql, address):
        args = shlex.split(self.on_leader(sql)[0][0])
        check(args[0] == "--join" and args[2] == "--copy" and args[4] == "--copies", "the new server's start: %s" % args)
        n = int(args[3])
        check("%d=%s" % (n, address) in args[5], "its address is among them: %s" % args)
        self.at[n] = address
        return n, args

    def add(self, address):
        return self.called("SELECT msql_group_add('%s')" % address, address)

    def replace(self, n, address):
        return self.called("SELECT msql_group_replace(%d, '%s')" % (n, address), address)

    def table(self, columns="server, role, waits"):
        try:
            return ask(self.servers[self.leader()], "SELECT %s FROM msql_group ORDER BY server" % columns)
        except (PgError, OSError, EOFError):
            return None

    # Those are the group's servers, each has a vote, and each knows it.
    def whole(self, *which):
        want = [[str(n), "votes", None] for n in sorted(which)]
        last = []

        def look():
            last[:] = [self.table()]
            if last[0] != want:
                return False
            for n in which:
                last[:] = ["of server %d" % n, ask(self.servers[n], "SELECT server, role FROM msql_group ORDER BY server")]
                if last[1] != [w[:2] for w in want]:
                    return False
            return True
        soon(lambda: "the group is %s, was %s" % (list(which), last), look, 60)

    def stop(self):
        for s in self.live().values():
            s.stop()


# Clients that write where the group is led, and what they were told.
class Writes:
    def __init__(self, g, after=0):
        self.g, self.told, self.tried, self.odd, self.ends = g, set(), after, [], threading.Event()
        self.t = threading.Thread(target=self.run, daemon=True)
        self.t.start()

    def run(self):
        c = None
        while not self.ends.is_set():
            self.tried += 1
            try:
                if c is None:
                    c = self.to_leader()
                    if c is None:
                        time.sleep(0.02)
                        continue
                _, err = c.query("INSERT INTO w VALUES (%d)" % self.tried)
                if err is None:
                    self.told.add(self.tried)
                    continue
                # As at any change of the lead (SE6).
                if err.fields.get("C") not in ("25006", "57P01", "57P03", "40003", "40001"):
                    self.odd.append(err.fields)
            except (PgError, OSError, EOFError):
                pass
            c = None
        if c:
            c.terminate()

    def to_leader(self):
        for s in list(self.g.servers.values()):
            if not s.there():
                continue
            try:
                c = connect(s, "app")
                res, err = c.query("SELECT pg_is_in_recovery()")
                if err is None and _ns["rows_of"](res) == [["f"]]:
                    return c
                c.terminate()
            except (PgError, OSError, EOFError):
                pass
        return None

    def go_on(self, what):
        n = len(self.told)
        soon("clients write: " + what, lambda: len(self.told) > n + 20)
        passed(what)

    def end(self, *which):
        self.ends.set()
        self.t.join()
        check(not self.odd, "errors that a change of the lead does not explain: %s" % self.odd[:3])
        for n in which:
            soon("server %d has what was told" % n, lambda: self.told <= {int(a) for a, in ask(self.g.servers[n], "SELECT a FROM w", "app")})
        print("%d told of %d" % (len(self.told), self.tried), flush=True)


# What a client that logs in hears.
def turned_away(s, words, db="app"):
    try:
        connect(s, db).terminate()
        return False
    except PgError as e:
        return e.code == "57P03" and words in e.fields.get("D", "")
    except (OSError, EOFError):
        return False


def replaced(secure):
    g = Servers("r", secure, ("INSERT INTO b SELECT i, repeat(md5(i::text), 30) FROM generate_series(1, 60000) i",))
    g.first()
    for i in (2, 3):
        n, args = g.add(g.address("m%d.lab" % i))
        check(n == i, "the group gives the numbers in turn: %d" % n)
        if i == 2:
            soon("it is said for whom the group waits", lambda: (g.table() or [[]])[-1] == ["2", "comes", "server 2 (127.0.0.1) does not answer: it may not have been started yet"])
        g.start(n, *args)
        g.whole(*range(1, n + 1))
    w = Writes(g)
    w.go_on("the group is whole")

    # A machine is lost, and another one takes its place elsewhere.
    lost = next(n for n in (1, 2, 3) if n != g.leader())
    g.servers[lost].kill()
    n, args = g.replace(lost, g.address("m4.lab"))
    check(n == 4, "a new number: %d" % n)
    w.go_on("one is lost")
    g.start(n, *args)
    stay = [x for x in (1, 2, 3) if x != lost]
    g.whole(*stay, 4)
    w.go_on("another one is there")
    count = ask(g.servers[4], "SELECT count(*), sum(length(s)) FROM b", "app")
    check(count == [["60000", str(60000 * 960)]], "the new server has the rows: %s" % count)
    check(ask(g.servers[4], "SELECT count(*) FROM pg_database WHERE datname IN ('app', 'other', 'postgres')") == [["3"]], "and all databases")

    # It lost its directory. Its number has had a vote, so the same start is of no use, and it says so. Its machine gets another number, and is the same.
    g.servers[4].kill()
    shutil.rmtree(g.dir(4))
    again = g.start(4, *args)
    soon("a number that had a vote", lambda: "server 4 has had a vote in the group" in again.said())
    soon("a client hears it", lambda: turned_away(again, "server 4 has had a vote in the group"))
    w.go_on("one has no memory")
    n, args = g.replace(4, g.at[4])
    check(n == 5, "a new number: %d" % n)
    again.stop()
    shutil.rmtree(g.dir(4))
    g.start(n, *args)
    g.whole(*stay, 5)
    w.go_on("it is the same machine")

    # The leader itself goes, while it works. It serves nobody after that, and does not start again.
    lead = g.leader()
    session = connect(g.servers[lead], "app")
    n, args = g.replace(lead, g.address("m6.lab"))
    time.sleep(1)
    check(ask(g.servers[lead], "SELECT role FROM msql_group WHERE here") == [["goes"]], "till the new one is there it stays")
    check(g.leader() == lead, "and leads")
    g.start(n, *args)
    now = [x for x in (*stay, 5) if x != lead]
    soon("the leader was removed", lambda: turned_away(g.servers[lead], "This server was removed from its group"), 60)

    def ended():
        try:
            return error_of(session, "SELECT 1")
        except (PgError, OSError, EOFError):
            return True
    soon("its sessions have ended", ended)
    g.servers[lead].stop()
    code, said = one_line("--data", g.dir(lead), *g.ways(g.at[lead]))
    check(code == 1 and "server %d was removed from its group" % lead in said, "a removed server does not start: %s" % said)
    del g.servers[lead]
    g.whole(*now, n)
    w.go_on("the leader was replaced")

    # A new server that is killed while it gets its files. It goes on, without --join too.
    gone = next(x for x in now if x != g.leader())
    g.servers[gone].kill()
    n, args = g.replace(gone, g.address("m7.lab"))
    now = [x for x in (*now, n - 1) if x != gone]
    s = g.start(n, *args)
    check(turned_away(s, "gets its databases") or "state of another server came" in s.said(), "nobody logs in before it has them")
    incoming = os.path.join(g.dir(n), "global")
    for pause in (0, 0.02, 0.1):
        soon("it begins", lambda: os.path.exists(os.path.join(incoming, "group.state")))
        time.sleep(pause)
        s.kill()
        s = g.start(n, *args[2:])
    g.whole(*now, n)
    now.append(n)
    w.go_on("it was killed three times")

    # One that was away when it was removed hears of it when it comes back. Its directory knows its group.
    away = next(x for x in now if x != g.leader())
    g.servers[away].kill()
    got = g.on_leader("SELECT msql_group_remove(%d)" % away)
    check(got == [["server %d goes" % away]], "a server is removed: %s" % got)
    now.remove(away)
    g.whole(*now)
    s = g.start(away)
    soon("it hears that it was removed", lambda: turned_away(s, "This server was removed from its group"))
    s.stop()
    del g.servers[away]

    # All start again with what their directories say. An old command line is no matter.
    w.go_on("two are left")
    w.end(*now)
    g.stop()
    for x in now:
        g.start(x, *(("--copies", "1=%s,%d=%s" % (g.address("m1.lab"), x, g.at[x]), "--copy", str(x)) if x == now[0] else ()))
    g.whole(*now)
    check("the group has no server 1" in g.servers[now[0]].said() or 1 in now, "what the command line says of an earlier time: %s" % g.servers[now[0]].said())
    g.on_leader("INSERT INTO w VALUES (-1)", "app")
    for x in now:
        soon("server %d has it" % x, lambda: ask(g.servers[x], "SELECT a FROM w WHERE a < 0", "app") == [["-1"]])
    g.stop()


def grows():
    alone = Server("--data", os.path.join(WORK, "alone"))
    c = connect(alone)
    refused(c, "SELECT msql_group_add('127.0.0.1:1')", "55000", "this database is not one of a group of servers")
    c.terminate()
    alone.stop()

    g = Servers("g")
    g.at[1] = g.address()
    # Without a way to others.
    s = g.servers[1] = Server("--data", g.dir(1), "--copies", "1=" + g.at[1], "--copy", "1")
    soon("one server leads", lambda: g.leader() == 1)
    c = connect(s)
    e = refused(c, "SELECT msql_group_add('127.0.0.1:1')", "55000", "this server has no way to other ones")
    check("--copies-plain" in e.get("D", ""), "what is missing: %s" % e)
    c.terminate()
    s.stop()
    for args, words in ((("--no-sync",), "does not go with --no-sync"),
                        (("--join", "0" * 36), "--join goes with --copies and --copy"),
                        (("--join", "0" * 36, "--copies", "1=" + g.at[1], "--copy", "1", "--copies-plain"), "no group's identifier"),
                        (("--join", "00000000-0000-4000-8000-000000000000", "--copies", "1=" + g.at[1], "--copy", "1", "--copies-plain"), "and --join says"),
                        (("--copies", "2=" + g.at[1], "--copy", "2"), "is of server 1 of its group, and --copy says 2"),
                        (("--copies", "1=" + g.at[1], "--copy", "0"), "--copy is a number from 1")):
        code, said = one_line("--data", g.dir(1), *args)
        check(code != 0 and words in said, "%s: \"%s\" wanted, was %s %s" % (args, words, code, said))
    g.start(1)                                              # its directory knows the rest
    w = Writes(g)
    w.go_on("one server")

    c = connect(g.servers[g.leader()])
    for sql, code, words in (("add('127.0.0.1')", "22023", "HOST:PORT"), ("add('a..b:1')", "22023", "no name of a host"), ("add('@127.0.0.1:1')", "22023", "the name is missing"),
                             ("add('a b@127.0.0.1:1')", "22023", "no name of a certificate"), ("add('127.0.0.1:0')", "22023", "a port is a number"),
                             ("add('%s')" % g.at[1], "42710", "has this address"), ("remove(1)", "55000", "is the last one of its group"), ("remove(7)", "42704", "has no server 7"),
                             ("remove(0)", "42704", "has no server 0"), ("replace(7, '127.0.0.1:1')", "42704", "has no server 7"), ("add(1)", "42883", ""), ("remove('x')", "22P02", "")):
        refused(c, "SELECT msql_group_" + sql, code, words)
    check(q(c, "SELECT msql_group_add(NULL), msql_group_remove(NULL), msql_group_replace(1, NULL)") == [[None] * 3], "nothing is done for a null")
    q(c, "CREATE ROLE no LOGIN")
    q(c, "SET ROLE no")
    for sql in ("add('127.0.0.1:1')", "remove(1)", "replace(1, '127.0.0.1:1')"):
        refused(c, "SELECT msql_group_" + sql, "42501", "permission denied for function msql_group_" + sql.split("(")[0])
    q(c, "RESET ROLE")

    # One that is called, and taken back. Its number is no other's.
    n, args = g.add(g.address())
    check(n == 2, "the first one that comes: %d" % n)
    refused(c, "SELECT msql_group_add('127.0.0.1:1')", "55000", "still comes")
    g.on_leader("SELECT msql_group_remove(2)")
    g.whole(1)
    refused(c, "SELECT msql_group_remove(2)", "42704", "was removed already")
    w.go_on("one was taken back")
    # If it comes all the same it hears of that.
    s = g.start(2, *args)
    soon("it was taken back", lambda: turned_away(s, "This server was removed from its group"))
    s.stop()
    del g.servers[2]

    # What a server that comes is refused.
    n, args = g.add(g.address())
    check(n == 3, "the next one: %d" % n)
    full = os.path.join(WORK, "alone")
    code, said = one_line("--data", full, "--copies-plain", *args)
    check(code == 1 and "give it an empty directory" in said, "--join in a directory with databases: %s" % said)
    other = [args[0], "00000000-0000-4000-8000-000000000000", *args[2:]]
    s = g.start(3, *other)
    time.sleep(1)
    check(turned_away(s, "gets its databases"), "the servers of another group give it nothing")
    s.stop()
    code, said = one_line("--data", g.dir(3), "--copies-plain")
    check(code == 1 and "has nothing from its group yet" in said, "it does not know where the others are: %s" % said)
    shutil.rmtree(g.dir(3))
    os.makedirs(g.dir(3))
    with open(os.path.join(g.dir(3), "pg_hba.conf"), "w") as f:
        f.write("host all all 127.0.0.1/32 trust\n")        # an administrator's file is in nobody's way
    os.makedirs(os.path.join(g.dir(3), "global"))           # nor is what a start left that was killed at once
    open(os.path.join(g.dir(3), "global", "group.id.new"), "w").close()
    g.start(3, *args)
    g.whole(1, 3)
    refused(connect(g.servers[3 if g.leader() == 1 else 1]), "SELECT msql_group_add('127.0.0.1:1')", "25006", "this server does not lead the group")
    now = [1, 3]
    for _ in range(3):
        n, args = g.add(g.address())
        g.start(n, *args)
        now.append(n)
        g.whole(*now)
    check(now == [1, 3, 4, 5, 6], "five servers: %s" % now)
    x = next(x for x in now if x != g.leader())
    refused(connect(g.servers[g.leader()]), "SELECT msql_group_replace(%d, '%s')" % (x, g.at[x]), "42710", "is to be stopped first")
    w.go_on("five servers")
    # Two of five may be lost.
    lost = [x for x in now if x != g.leader()][:2]
    for x in lost:
        g.servers[x].kill()
    w.go_on("three of five")
    for x in lost:
        g.start(x)
    g.whole(*now)
    # Databases and roles come to all.
    g.on_leader("CREATE ROLE late")
    g.on_leader("CREATE DATABASE late OWNER late")
    for x in now:
        soon("server %d has the database" % x, lambda: ask(g.servers[x], "SELECT count(*) FROM pg_class WHERE relname = 'pg_class'", "late") == [["1"]])

    # And back to one. Each time the one that leads goes, so the last one has led with all the others gone.
    while len(now) > 1:
        x = g.leader()
        g.on_leader("SELECT msql_group_remove(%d)" % x)
        soon("server %d was removed" % x, lambda: turned_away(g.servers[x], "This server was removed from its group"), 60)
        now.remove(x)
        g.servers.pop(x).stop()
        code, said = one_line("--data", g.dir(x), "--make-group")
        check(code == 1 and "server %d was removed from its group" % x in said, "a group is not given up by who is not in it: %s" % said)
        g.whole(*now)
        w.go_on("%d servers" % len(now))
    w.end(*now)
    last = now[0]
    g.stop()
    g.start(last)
    g.whole(last)
    check(int(ask(g.servers[last], "SELECT count(*) FROM w", "app")[0][0]) >= len(w.told), "the rows are there")
    g.stop()


def group_id(data):
    return dict(line.split(" ", 1) for line in open(os.path.join(data, "global", "group.id")).read().splitlines() if " " in line)


def moves():
    g = Servers("m", setup=("CREATE TABLE late(a int PRIMARY KEY)",))
    g.at[1] = g.address()
    twin = os.path.join(WORK, "twin")
    shutil.copytree(g.dir(1), twin)
    code, said = one_line("--data", g.dir(1), "--copies", "1=%s,2=127.0.0.1:1" % g.at[1], "--copy", "1", "--copies-plain")
    check(code == 1 and "has one server at first" in said and "--copies \"1=%s\" --copy 1" % g.at[1] in said, "a group begins with one server: %s" % said)
    g.start(1, "--copies", "1=" + g.at[1], "--copy", "1")
    for _ in (2, 3):
        n, args = g.add(g.address())
        g.start(n, *args)
        g.whole(*range(1, n + 1))
    # SE8: what was copied is another group.
    s = Server("--data", twin, "--copies", "1=%s" % g.address(), "--copy", "1", "--copies-plain")
    soon("the copy leads itself", lambda: ask(s, "SELECT DISTINCT state FROM msql_copies") == [["leads"]])
    s.stop()
    groups = [group_id(d)["group"] for d in (g.dir(1), g.dir(2), twin)]
    check(groups[0] == groups[1] != groups[2], "their groups: %s" % groups)

    w = Writes(g)
    c = connect(g.servers[g.leader()])
    for sql, code, words in (("7, '127.0.0.1:1'", "42704", "has no server 7"), ("1, '127.0.0.1'", "22023", "HOST:PORT"), ("1, '%s'" % g.at[2], "42710", "")):
        refused(c, "SELECT msql_group_move(%s)" % sql, code, words)
    check(q(c, "SELECT msql_group_move(1, NULL), msql_group_move(NULL, 'a:1')") == [[None] * 2], "nothing is done for a null")
    q(c, "CREATE ROLE no LOGIN")
    q(c, "SET ROLE no")
    refused(c, "SELECT msql_group_move(1, '127.0.0.1:1')", "42501", "permission denied for function msql_group_move")
    c.terminate()

    shown = lambda n: dict(ask(g.servers[n], "SELECT server, address FROM msql_group"))

    def all_connected():
        g.whole(*g.servers)
        for n in g.servers:
            soon("server %d has the addresses, and a way to all" % n, lambda: shown(n) == {str(m): a for m, a in g.at.items()}
                 and ask(g.servers[n], "SELECT count(*) FROM msql_group WHERE connected") == [["3"]])

    def moved(n, to):
        g.at[n] = to
        return g.on_leader("SELECT msql_group_move(%d, '%s')" % (n, to))[0][0]
    w.go_on("the group is whole")
    # One that follows, and the one that leads.
    for leads in (False, True, False):
        n = next(n for n in g.servers if (n == g.leader()) == leads)
        said = moved(n, g.address())
        check(said.startswith("server %d moves to %s" % (n, g.at[n])), "what it says: %s" % said)
        for m in g.servers:
            soon("server %d hears where it is to be" % m, lambda: shown(m)[str(n)] == g.at[n])
        g.servers[n].stop()
        g.start(n)
        all_connected()
        w.go_on("server %d has moved, that %s" % (n, "led" if leads else "followed"))
    # A directory is one process's, also for what begins with a change of its files: the server that works there goes on, and starts again.
    n = next(n for n in g.servers if n != g.leader())
    mine = lambda: {f: open(os.path.join(g.dir(n), "global", f)).read() for f in ("group.id",)}
    before = mine()
    cut = os.path.join(g.dir(n), "being_made.mdb.new")       # a start takes that for what a crash left
    open(cut, "w").close()
    for args in (("--make-group",), ("--move", "%d=127.0.0.1:1" % n), ("--copies-plain",)):
        code, said = one_line("--data", g.dir(n), *args)
        check(code == 1 and "another msqld works in" in said, "%s beside a server: %s %s" % (args[0], code, said))
    check(mine() == before and os.path.exists(cut) and "\nmoves " not in open(os.path.join(g.dir(n), "global", "group.state")).read(), "nothing was changed: %s" % mine())
    os.remove(cut)
    g.servers[n].kill()
    g.start(n)
    all_connected()
    w.go_on("others tried server %d's directory" % n)
    # One that could not hear of it.
    n = next(n for n in g.servers if n != g.leader())
    g.servers[n].kill()
    moved(n, g.address())
    code, said = one_line("--data", g.dir(n), "--move", "%d=%s" % (n, g.at[n]))
    check(code == 0 and "server %d is at %s now" % (n, g.at[n]) in said, "--move: %s" % said)
    g.start(n)
    all_connected()
    w.go_on("server %d was told by --move" % n)
    # One moves while another one is away, and then who led is away. The two that are there have a majority, though one of them has the old address.
    lead = g.leader()
    n, late = (m for m in g.servers if m != lead)
    g.servers[late].kill()
    moved(n, g.address())
    soon("server %d hears where it is to be" % n, lambda: shown(n)[str(n)] == g.at[n])
    g.servers[n].stop()
    g.start(n)
    w.go_on("server %d has moved while server %d was away" % (n, late))
    g.servers[lead].kill()
    g.start(late)
    w.go_on("server %d hears from server %d where that is" % (late, n))
    g.start(lead)
    all_connected()
    # All are elsewhere, and none was asked before.
    w.end(*g.servers)
    g.stop()
    for args, words in ((("7=127.0.0.1:1",), "the group has no server 7"), (("1=127.0.0.1",), "ID=HOST:PORT"), (("1=" + g.at[2],), "would have one address")):
        code, said = one_line("--data", g.dir(1), "--move", *args)
        check(code == 1 and words in said, "--move %s: %s" % (args, said))
    code, said = one_line("--data", twin + "_none", "--move", "1=127.0.0.1:1")
    check(code == 1 and "is of no server of a group" in said, "--move in an empty directory: %s" % said)
    for n in g.at:
        g.at[n] = g.address()
    to = ",".join("%d=%s" % x for x in g.at.items())
    for n in g.at:
        code, said = one_line("--data", g.dir(n), "--move", to)
        check(code == 0 and "server 3 is at" in said, "--move: %s" % said)
    code, said = one_line("--data", g.dir(1), "--move", to)
    check(code == 0 and "has these addresses already" in said, "--move once more: %s" % said)
    for n in g.at:
        g.start(n)
    all_connected()
    state = lambda n: open(os.path.join(g.dir(n), "global", "group.state")).read()
    for n in g.at:
        soon("server %d has them from the group" % n, lambda: "\nmoves " not in state(n))
    passed("all have moved")

    # SE7: all are killed while they write, and the group is given up where it was led.
    for round_ in range(2):
        w = Writes(g, 1000000 * (round_ + 1))
        w.go_on("it writes")
        lead = g.leader()
        time.sleep(1.5 + 0.4 * round_)
        for s in g.servers.values():
            s.kill()
        w.end()
        if not round_:
            # A start of --make-group that was killed: nobody takes the directory for a server of the group after that.
            path = os.path.join(g.dir(lead), "global", "group.id")
            old = open(path).read()
            open(path, "a").write("ends 1\n")
            code, said = one_line("--data", g.dir(lead), "--copies-plain")
            check(code == 1 and "run --make-group once more" in said, "it was being given up: %s" % said)
            open(path, "w").write(old)
            g.start(lead)
            g.servers[lead].kill()
            # What it gives up is said before it is forgotten, whoever reads that.
            if SHIM:
                d = g.dir(lead) + "_cut"
                shutil.copytree(g.dir(lead), d)
                last = "remove " + os.path.join(d, "global", "group.id")
                env = dict(os.environ, LD_PRELOAD=SHIM, NAMES_LOG=os.path.join(WORK, "names"), NAMES_KILL=last + "\n")
                r = subprocess.run([MSQLD, "--data", d, "--make-group"], capture_output=True, text=True, env=env, timeout=60)
                check(r.returncode == -9 and "gives up its group" in r.stdout, "killed when it was given up: %s %s" % (r.returncode, r.stdout + r.stderr))
                code, said = one_line("--data", d, "--make-group")
                check(code == 0 and "begins a new group" in said, "--make-group once more: %s" % said)
        for n in g.at if round_ else (lead,):
            id_ = group_id(g.dir(n))
            code, said = one_line("--data", g.dir(n), "--make-group")
            check(code == 0 and "server %d gives up its group %s, which had also the servers" % (n, id_["group"]) in said and "begins a new group" in said, "--make-group: %s" % said)
            check("had stopped here" not in said and "has no file here" not in said, "its databases: %s" % said)
            s = Server("--data", g.dir(n), "--copies", "1=%s" % g.address(), "--copy", "1", "--copies-plain")
            soon("the new group leads", lambda: ask(s, "SELECT DISTINCT state FROM msql_copies") == [["leads"]])
            there = {int(a) for a, in ask(s, "SELECT a FROM w", "app")}
            if n == lead:
                check(w.told <= there, "%d of %d that were told of are lost" % (len(w.told - there), len(w.told)))
            check(ask(s, "SELECT count(*) FROM b", "app") == [["0"]] and group_id(g.dir(n))["group"] != id_["group"], "it is another group")
            s.stop()
            passed("the group is given up where server %d was: %d told of" % (n, len(w.told)))
        if not round_:
            # Another one, of three again.
            for n in g.at:
                if n != lead:
                    shutil.rmtree(g.dir(n))
            if lead != 1:
                os.rename(g.dir(lead), g.dir(1))
            g.servers, g.at = {}, {1: g.address()}
            code, said = one_line("--data", g.dir(1), "--make-group")
            check(code == 0 and "which had also" not in said and "gives up its group" in said, "a group of one: %s" % said)
            g.start(1, "--copies", "1=" + g.at[1], "--copy", "1")
            g.on_leader("DELETE FROM w", "app")
            for _ in (2, 3):
                n, args = g.add(g.address())
                g.start(n, *args)
                g.whole(*range(1, n + 1))


def main():
    shutil.rmtree(WORK, ignore_errors=True)
    os.makedirs(WORK)
    try:
        {"replaced": lambda: replaced(False), "certificates": lambda: replaced(True), "grows": grows, "moves": moves}[KIND]()
    finally:
        for s in running:
            if s.there():
                s.kill()
    print("%s: %.1f s" % (KIND, time.time() - began))
    if failures:
        for f in sorted(os.listdir(WORK)):
            if f.startswith("log"):
                sys.stderr.write("---- %s\n%s" % (f, open(os.path.join(WORK, f)).read()[-3000:]))
        print("%d failures" % len(failures))
        sys.exit(1)
    print("ok")


main()
