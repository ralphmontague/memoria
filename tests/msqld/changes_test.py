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

# changes_of in the server (docs/sql-changes-design.md): what a listener is told, put together, is
# the relation; it is told at once, of durable commits only; it holds no place that others need; it is
# cancelled, it goes with its client, and a server stops with it.
#
#   changes_test.py MSQLD WORKDIR STORE [SECONDS] [SEED]

import collections
import os
import random
import shutil
import signal
import socket
import struct
import subprocess
import sys
import threading
import time

MSQLD, WORK, STORE = sys.argv[1], sys.argv[2], sys.argv[3]
DURATION = float(sys.argv[4]) if len(sys.argv) > 4 else 6.0
SEED = int(sys.argv[5]) if len(sys.argv) > 5 else 1

_src = open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "msqld_test.py")).read()
_ns = {"__name__": "msqld_changes_client"}
_argv = sys.argv
sys.argv = [_argv[0], MSQLD, WORK]
exec(compile(_src[:_src.rindex("\nmain()")], "msqld_test.py", "exec"), _ns)
sys.argv = _argv
Client, rows_of = _ns["Client"], _ns["rows_of"]

shutil.rmtree(WORK, ignore_errors=True)
os.makedirs(WORK)
DATA = os.path.join(WORK, "data")
failures = []


def check(ok, what):
    if not ok:
        failures.append(what)
        print("FAILED: " + what, flush=True)


class Server:
    def __init__(self, *args):
        self.err = open(os.path.join(WORK, "err"), "a+")
        self.p = subprocess.Popen([MSQLD, "--superuser-for-unknown", "--listen", "127.0.0.1:0", "--data", DATA, "--threads", "4", "--store", STORE, *args],
                                  stdout=subprocess.PIPE, stderr=self.err, text=True)
        line = self.p.stdout.readline()
        if "127.0.0.1:" not in line:
            self.err.seek(0)
            raise SystemExit("the server did not start: %r\n%s" % (line, self.err.read()[-3000:]))
        self.port = int(line.split("127.0.0.1:")[1].split(",")[0])

    def client(self):
        c = Client(self.port, user="postgres", params={"database": "postgres"})
        c.sock.settimeout(30)
        return c

    def stop(self):
        at = time.time()
        self.p.send_signal(signal.SIGTERM)
        try:
            code = self.p.wait(timeout=30)
        except subprocess.TimeoutExpired:
            self.p.kill()
            code = "none in 30 s"
        check(code == 0, "msqld exits 0 at SIGTERM (was %s)" % code)
        return time.time() - at


def q(c, sql):
    res, err = c.query(sql)
    if err:
        raise RuntimeError("%s: %s" % (sql[:200], err.fields))
    return [tuple(None if v is None else v.decode() if isinstance(v, bytes) else v for v in r) for r in rows_of(res)]


def code_of(c, sql):
    _, err = c.query(sql)
    return err.fields.get("C") if err else None


class Listener:
    """A statement whose rows are read as they come."""

    def __init__(self, server, sql):
        self.c = server.client()
        self.c.send(b"Q", sql.encode() + b"\0")

    # A row, or the error's fields as a dict, or None at the end.
    def next(self, timeout=20):
        self.c.sock.settimeout(timeout)
        while True:
            t, b = self.c.recv()
            if t == b"D":
                return tuple(None if v is None else v.decode() for v in self.c.data_row(b))
            if t == b"d":
                return b.decode()
            if t == b"E":
                return self.c.fields(b)
            if t == b"Z":
                return None

    def cancel(self, server):
        with socket.create_connection(("127.0.0.1", server.port), timeout=10) as s:
            s.sendall(struct.pack("!iiii", 16, 80877102, self.c.pid, self.c.key))


def listening(c):
    return int(q(c, "SELECT count(*) FROM pg_stat_activity WHERE query LIKE '%changes_of%' AND query NOT LIKE '%pg_stat_activity%' AND state = 'active'")[0][0])


def until(what, fn, seconds=10):
    end = time.time() + seconds
    while time.time() < end:
        if fn():
            return
        time.sleep(0.05)
    check(False, what)


def one_by_one():
    s = Server("--max-active", "1")
    c = s.client()
    q(c, "CREATE TABLE t(k int PRIMARY KEY, g int); INSERT INTO t VALUES (1, 1), (2, 2)")
    all_ = [Listener(s, "SELECT * FROM changes_of('t')") for _ in range(3)]
    for l in all_:
        check(sorted(l.next()[2] for _ in range(2)) == ["1", "2"], "the rows of the beginning")
    # Three wait, with a place for one: others go on, and each is told at once.
    worst = 0
    for i in range(10, 30):
        q(c, "INSERT INTO t VALUES (%d, 0)" % i)
        at = time.time()
        for l in all_:
            r = l.next()
            check(r[0] == "1" and r[2] == str(i), "the row that came: %r" % (r,))
        worst = max(worst, time.time() - at)
    print("told of a commit after %.1f ms at worst" % (worst * 1000), flush=True)
    check(worst < 2, "told of a commit after %.2f s" % worst)

    check(listening(c) == 3, "three listen in pg_stat_activity: %d" % listening(c))
    events = q(c, "SELECT DISTINCT wait_event FROM pg_stat_activity WHERE query LIKE 'SELECT * FROM changes_of%'")
    check(events == [("ChangesOf",)], "what they wait for: %r" % events)

    all_[0].cancel(s)
    r = all_[0].next()
    check(isinstance(r, dict) and r["C"] == "57014", "cancelled: %r" % (r,))
    check(all_[0].next() is None, "ready after a cancel")
    check(q(all_[0].c, "SELECT count(*) FROM t") == [("22",)], "the session goes on")
    all_[1].c.sock.close()            # with no goodbye
    until("a listener goes with its client", lambda: listening(c) == 1)
    q(c, "UPDATE t SET g = 5 WHERE k = 1")
    check([all_[2].next()[0] for _ in range(2)] == ["-1", "1"], "the third goes on")

    # COPY, as `copy (select ..) to stdout`; conditions; the end.
    l = Listener(s, "COPY (SELECT change, k FROM changes_of('t', start => 'end') WHERE g = 9) TO STDOUT")
    until("COPY listens", lambda: listening(c) == 2)
    time.sleep(0.3)
    q(c, "INSERT INTO t VALUES (100, 8), (101, 9)")
    check(l.next() == "1\t101\n", "COPY's row")
    check(all_[2].next()[2] in ("100", "101"), "the other's row")

    # The extended protocol: all the rows, not some at a time.
    e = s.client()
    text = b"\0SELECT k FROM changes_of('t') LIMIT 3\0\0\0"
    for most, want in ((0, None), (2, "0A000")):
        e.send(b"P", text)
        e.send(b"B", b"\0\0\0\0\0\0\0\0")
        e.send(b"E", b"\0" + struct.pack("!i", most))
        e.send(b"S")
        res, err = e.results()
        check((err.fields["C"] if err else None) == want, "Execute with at most %d rows: %r" % (most, err and err.fields))
        if not want:
            check(len(rows_of(res)) == 3, "Execute's rows")
    # A prepared statement's by its name: its text does not say what it is.
    q(e, "PREPARE x AS SELECT k FROM changes_of('t') LIMIT 3")
    check(len(q(e, "EXECUTE x")) == 3, "EXECUTE's rows")
    q(e, "PREPARE y AS SELECT * FROM changes_of('t', start => 'end')")
    e.send(b"Q", b"EXECUTE y\0")
    until("EXECUTE listens", lambda: q(c, "SELECT count(*) FROM pg_stat_activity WHERE wait_event = 'ChangesOf'") == [("3",)])
    q(c, "INSERT INTO t VALUES (200, 1)")
    t, b = e.recv()
    while t != b"D":
        t, b = e.recv()
    check(e.data_row(b)[2] == b"200", "EXECUTE's row as it comes")
    with socket.create_connection(("127.0.0.1", s.port), timeout=10) as x:
        x.sendall(struct.pack("!iiii", 16, 80877102, e.pid, e.key))
    check(e.results()[1].fields["C"] == "57014", "EXECUTE cancelled")
    check(code_of(e, "SELECT 1; SELECT * FROM changes_of('t')") == "25001", "with others in one message: a transaction")
    check(code_of(e, "BEGIN; SELECT * FROM changes_of('t')") == "25001", "in a transaction")
    q(e, "ROLLBACK")
    check(code_of(e, "SET statement_timeout = '300ms'; SELECT 1") is None, "a setting")
    check(code_of(e, "SELECT * FROM changes_of('t')") == "57014", "statement_timeout")
    took = s.stop()
    check(took < 10, "a server with listeners stops in %.1f s" % took)
    shutil.rmtree(DATA, ignore_errors=True)


# A listener's rows put together.
class Replica(threading.Thread):
    def __init__(self, server, relation):
        super().__init__(daemon=True)
        self.relation = relation
        self.l = Listener(server, "SELECT * FROM changes_of('%s')" % relation)
        self.has = collections.Counter()
        self.last = 0
        self.ended = None
        self.lock = threading.Lock()
        self.start()

    def run(self):
        try:
            while True:
                r = self.l.next(120)
                if r is None or isinstance(r, dict):
                    self.ended = r
                    return
                with self.lock:
                    if int(r[1]) < self.last:
                        check(False, "%s: commit %s after %d" % (self.relation, r[1], self.last))
                    self.last = int(r[1])
                    self.has[r[2:]] += int(r[0])
                    if self.has[r[2:]] < 0:
                        check(False, "%s: a row that was not there went: %r" % (self.relation, r))
                    if not self.has[r[2:]]:
                        del self.has[r[2:]]
        except (EOFError, OSError) as x:
            self.ended = repr(x)

    def rows(self):
        with self.lock:
            return collections.Counter(self.has)


def load():
    s = Server()
    c = s.client()
    q(c, "CREATE TABLE a(k int PRIMARY KEY, n int NOT NULL); INSERT INTO a SELECT x, 1000 FROM generate_series(0, 49) x;"
         "CREATE TABLE log(who int, n int); CREATE INDEX ON log(who)")
    q(c, "CREATE MATERIALIZED VIEW total WITH (incremental = true) AS SELECT k % 5 AS g, sum(n) AS n FROM a GROUP BY k % 5")
    stop = threading.Event()
    done = collections.Counter()

    def writer(i):
        rnd = random.Random(SEED * 100 + i)
        w = s.client()
        n = 0
        while not stop.is_set():
            x, y, m = rnd.randrange(50), rnd.randrange(50), rnd.randint(1, 9)
            n += 1
            move = "UPDATE a SET n = n - %d WHERE k = %d; UPDATE a SET n = n + %d WHERE k = %d" % (m, x, m, y)
            text = rnd.choice(["BEGIN; %s; INSERT INTO log VALUES (%d, %d); COMMIT" % (move, i, n), "BEGIN; %s; ROLLBACK" % move,
                               "BEGIN; %s; SAVEPOINT p; DELETE FROM a; ROLLBACK TO p; COMMIT" % move, "DELETE FROM log WHERE who = %d" % i])
            _, err = w.query(text)
            if err:
                check(err.fields["C"] in ("40P01", "40001", "55P03"), "a writer: %s" % err.fields)
                w.query("ROLLBACK")
            else:
                done["transactions"] += 1

    writers = [threading.Thread(target=writer, args=(i,), daemon=True) for i in range(4)]
    for w in writers:
        w.start()
    replicas, rnd = [], random.Random(SEED)
    end = time.time() + DURATION
    while time.time() < end:
        # They begin, and some go, while others write.
        if len(replicas) < 12:
            replicas.append(Replica(s, rnd.choice(["a", "log", "total"])))
        elif rnd.random() < 0.3:
            replicas.pop(rnd.randrange(len(replicas))).l.c.sock.close()
        time.sleep(0.1)
    stop.set()
    for w in writers:
        w.join(30)
    for r in replicas:
        want = collections.Counter(q(c, "SELECT * FROM " + r.relation))
        until("%s: what was told is not what is there (%s)" % (r.relation, r.ended), lambda: r.rows() == want)
    print("%d transactions, %d listeners" % (done["transactions"], len(replicas)), flush=True)
    check(done["transactions"] > 20, "transactions: %d" % done["transactions"])

    if STORE == "memory":
        s.stop()
        return
    # W2: killed at any moment, what a listener was told of is in the store.
    l = Replica(s, "log")
    q(c, "DELETE FROM log")
    until("told of the DELETE", lambda: not l.rows())
    sent = [0]

    def inserts():
        w = s.client()
        try:
            while True:
                sent[0] += 1
                w.query("INSERT INTO log VALUES (99, %d)" % sent[0])
        except (EOFError, OSError, RuntimeError):
            pass

    t = threading.Thread(target=inserts, daemon=True)
    t.start()
    time.sleep(1.5)
    s.p.kill()
    s.p.wait()
    t.join(30)
    l.join(30)
    told = l.rows()
    check(len(told) > 5, "told of %d before the kill" % len(told))
    s = Server()
    there = collections.Counter(q(s.client(), "SELECT * FROM log"))
    missing = told - there
    check(not missing, "told of, and not in the store after a SIGKILL: %r" % list(missing)[:5])
    print("killed: told of %d, there are %d" % (len(told), len(there)), flush=True)
    s.stop()


one_by_one()
load()
if failures:
    print("%d failures" % len(failures))
    sys.exit(1)
print("ok")
