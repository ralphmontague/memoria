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

# Incremental views, of SQL and of Datalog, under many sessions
# (docs/datalog-views-review.md, R8): writers' transactions that commit, roll
# back and go back to savepoints; statements cancelled, sessions
# ended, timeouts of milliseconds; views made and dropped meanwhile; the server
# killed (SIGKILL) and started again. In every snapshot that anybody takes, a
# view is what its query gives.
#
#   views_test.py MSQLD WORKDIR [SECONDS] [KILLS] [STORE] [SEED]

import os
import random
import shutil
import signal
import subprocess
import sys
import threading
import time

MSQLD, WORK = sys.argv[1], sys.argv[2]
DURATION = float(sys.argv[3]) if len(sys.argv) > 3 else 12.0
KILLS = int(sys.argv[4]) if len(sys.argv) > 4 else 3
STORE = sys.argv[5] if len(sys.argv) > 5 else "oltp"
SEED = int(sys.argv[6]) if len(sys.argv) > 6 else 1

_src = open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "msqld_test.py")).read()
_ns = {"__name__": "msqld_views_client"}
_argv = sys.argv
sys.argv = [_argv[0], MSQLD, WORK]
exec(compile(_src[:_src.rindex("\nmain()")], "msqld_test.py", "exec"), _ns)
sys.argv = _argv
Client, rows_of = _ns["Client"], _ns["rows_of"]

shutil.rmtree(WORK, ignore_errors=True)
os.makedirs(WORK)
DATA = os.path.join(WORK, "data")
env = dict(os.environ, TMPDIR=WORK, TSAN_OPTIONS="halt_on_error=0 exitcode=66 " + os.environ.get("TSAN_OPTIONS", ""))
errors, counts, lock = [], {}, threading.Lock()
# What the load itself causes: cancelled, ended, waited too long, a cycle of waits, a transaction that failed, a key that is there,
# a view that another dropped, a column that another renamed.
EXPECTED = {"57014", "57P01", "55P03", "40P01", "40001", "25P02", "23505", "42704", "42P01", "42703"}

NODES = 14
TABLES = """
CREATE TABLE edge(id bigserial PRIMARY KEY, a int NOT NULL, b int NOT NULL, w int);
CREATE TABLE node(k int PRIMARY KEY, name text NOT NULL, g int NOT NULL);
CREATE TABLE log(s text PRIMARY KEY, n int NOT NULL);
INSERT INTO node SELECT x, 'n' || x, x % 3 FROM generate_series(0, 13) x;
INSERT INTO edge(a, b, w) SELECT x, x + 1, x FROM generate_series(0, 5) x;
"""
REACH = "WITH RECURSIVE r(a, b) AS (SELECT a, b FROM edge UNION SELECT r.a, e.b FROM r JOIN edge e ON e.a = r.b) SELECT a, b FROM r"
# A view: its name, how it is made, and the query that gives the same.
VIEWS = [
    ("v_reach", "DATALOG $$ .table edge(a, b) .decl r(a: number, b: number) r(a, b) :- edge(a, b). r(a, c) :- r(a, b), edge(b, c). .output r $$", REACH),
    ("v_join", None, "SELECT e.id, n.name, m.name AS other FROM edge e JOIN node n ON n.k = e.a JOIN node m ON m.k = e.b WHERE n.g < 2"),
    ("v_count", None, "SELECT n.g, count(*) AS n, sum(e.w) AS w, min(e.b) AS least FROM node n JOIN edge e ON e.a = n.k GROUP BY n.g"),
    ("v_left", None, "SELECT n.k, n.name, e.w FROM node n LEFT JOIN edge e ON e.a = n.k AND e.w > 3"),
    ("v_none", None, "SELECT k FROM node WHERE NOT EXISTS (SELECT 1 FROM edge WHERE edge.a = node.k)"),
    ("v_over", None, "SELECT a, count(*) AS n FROM v_reach GROUP BY a"),
    ("v_log", None, "SELECT count(*) AS c, sum(n) AS n FROM log"),
]
QUERY = {name: query for name, _, query in VIEWS}
QUERY["v_over"] = "SELECT a, count(*) FROM (%s) r GROUP BY a" % REACH


def make(name, how, query):
    return "CREATE MATERIALIZED VIEW %s WITH (incremental = true) AS %s" % (name, how or query)


# How many rows the view has too many or too few, in one snapshot.
def differs(view, query):
    return "SELECT '%s', count(*) FROM ((TABLE %s EXCEPT ALL (%s)) UNION ALL ((%s) EXCEPT ALL TABLE %s)) d" % (view, view, query, query, view)


ALL = " UNION ALL ".join(differs(v, q) for v, q in QUERY.items())


class Server:
    def __init__(self):
        self.err = open(os.path.join(WORK, "stderr"), "a+")
        self.p = subprocess.Popen([MSQLD, "--superuser-for-unknown", "--listen", "127.0.0.1:0", "--data", DATA, "--threads", "6", "--store", STORE, "--cache-budget", "64"],
                                  stdout=subprocess.PIPE, stderr=self.err, text=True, env=env)
        line = self.p.stdout.readline()
        if "127.0.0.1:" not in line:
            self.err.seek(0)
            raise SystemExit("the server did not start: %r\n%s" % (line, self.err.read()[-3000:]))
        self.port = int(line.split("127.0.0.1:")[1].split(",")[0])


server = None


def client():
    c = Client(server.port, user="postgres", params={"database": "postgres"})
    c.sock.settimeout(120)
    return c


def q(c, sql):
    res, err = c.query(sql)
    if err:
        raise RuntimeError("%s: %s" % (sql[:200], err.fields))
    return rows_of(res)


def note(k):
    with lock:
        counts[k] = counts.get(k, 0) + 1


def wrong(what):
    with lock:
        errors.append(what)


# Every view against its query. Whether it was answered.
def look(c, where):
    res, err = c.query(ALL)
    if err:
        if err.fields.get("C") not in EXPECTED:
            wrong("%s: %s" % (where, err.fields))
        note("look " + err.fields.get("C", "?"))
        return False
    bad = [r for r in rows_of(res) if r[1] != "0"]
    if bad:
        wrong("%s: views that differ, and by how many rows: %s" % (where, bad))
    note("look")
    return True


def change(rnd):
    c = rnd.random()
    x, y, z = rnd.randrange(NODES), rnd.randrange(NODES), rnd.randint(0, 9)
    if c < 0.35:
        return "INSERT INTO edge(a, b, w) VALUES %s" % ", ".join("(%d, %d, %s)" % (rnd.randrange(NODES), rnd.randrange(NODES), rnd.choice(["NULL", str(z)])) for _ in range(rnd.randint(1, 3)))
    if c < 0.6:
        return "DELETE FROM edge WHERE %s" % rnd.choice(["a = %d" % x, "a = %d AND b < %d" % (x, y), "id %% 5 = %d" % (z % 5), "w = %d" % z])
    if c < 0.75:
        return "UPDATE edge SET %s WHERE a = %d" % (rnd.choice(["b = %d" % y, "w = w + 1", "a = %d" % y, "w = NULL"]), x)
    if c < 0.85:
        return "UPDATE node SET %s WHERE k = %d" % (rnd.choice(["name = name || 'x'", "g = %d" % rnd.randint(0, 3), "name = 'n%d'" % z]), x)
    if c < 0.92:
        return "INSERT INTO node VALUES (%d, 'm%d', %d) ON CONFLICT (k) DO %s" % (rnd.randrange(NODES), z, z % 4, rnd.choice(["NOTHING", "UPDATE SET g = excluded.g"]))
    if c < 0.97:
        return "DELETE FROM node WHERE k = %d" % x
    if c < 0.98:
        return "TRUNCATE edge"
    # Fails, after rows of it were written.
    return "INSERT INTO edge(a, b, w) SELECT x, x, 1 / (3 - x) FROM generate_series(1, 5) x"


acked, sent = {}, {}


def writer(i, stop):
    rnd = random.Random(SEED * 1000 + i)
    c, n = None, 0
    while not stop.is_set():
        try:
            if c is None:
                c = client()
                q(c, "SET lock_timeout = '20s'")
            q(c, "SET statement_timeout = '%s'" % rnd.choice(["1ms", "3ms", "20ms"] + ["0"] * 9))
            # One alone, or some in a transaction.
            if rnd.random() < 0.3:
                _, err = c.query(change(rnd))
                note("alone" if not err else err.fields.get("C"))
                if err and err.fields.get("C") not in EXPECTED | {"22012"}:
                    wrong("a statement: %s" % err.fields)
                continue
            _, err = c.query("BEGIN")
            if err:
                continue
            n += 1
            mark = "%d.%d" % (i, n)
            ok = True
            for _ in range(rnd.randint(1, 4)):
                point = rnd.random() < 0.3
                if point and c.query("SAVEPOINT p")[1]:
                    ok = False
                    break
                _, err = c.query(change(rnd))
                if err:
                    if err.fields.get("C") not in EXPECTED | {"22012"}:
                        wrong("a statement in a transaction: %s" % err.fields)
                    note(err.fields.get("C"))
                    ok = point and not c.query("ROLLBACK TO p")[1]
                elif point and rnd.random() < 0.5:
                    ok = not c.query("ROLLBACK TO p")[1]
                    note("back to a savepoint")
                if not ok:
                    break
                if rnd.random() < 0.2:
                    look(c, "in a transaction")
            ok = ok and not c.query("INSERT INTO log VALUES ('%s', %d)" % (mark, n))[1]
            with lock:
                sent[mark] = True
            how = rnd.random()
            if how < 0.15:
                c.query("ROLLBACK")
                with lock:
                    del sent[mark]
                note("rolled back")
            elif how < 0.25:
                # There are none: it is rolled back.
                _, err = c.query("PREPARE TRANSACTION '%s'" % mark)
                if not err and ok:              # of one that failed it is a ROLLBACK
                    wrong("PREPARE TRANSACTION was taken")
                with lock:
                    del sent[mark]
                note("PREPARE refused")
            else:
                res, err = c.query("COMMIT")
                if ok and not err and res[-1][2] == "COMMIT":
                    with lock:
                        acked[mark] = True
                    note("committed")
        except (OSError, EOFError, RuntimeError):
            note("connection lost")
            c = None


def reader(i, stop):
    rnd = random.Random(SEED * 1000 + 100 + i)
    c = None
    while not stop.is_set():
        try:
            if c is None:
                c = client()
            if rnd.random() < 0.6:
                look(c, "a reader")
                continue
            # What a snapshot has it goes on having.
            q(c, "BEGIN ISOLATION LEVEL REPEATABLE READ")
            v = rnd.choice(sorted(QUERY))
            had = c.query("TABLE %s" % v)
            time.sleep(rnd.random() * 0.05)
            has = c.query("TABLE %s" % v)
            if not had[1] and not has[1] and sorted(rows_of(had[0]), key=str) != sorted(rows_of(has[0]), key=str):
                wrong("%s is another in one snapshot" % v)
            if not had[1] and not has[1]:
                look(c, "an older snapshot")
            c.query("ROLLBACK")
        except (OSError, EOFError, RuntimeError):
            note("connection lost")
            c = None


renamed = {}


def maker(round, stop):
    rnd = random.Random(SEED * 1000 + 200 + round)
    c, n = None, 1000 * round
    while not stop.is_set():
        try:
            if c is None:
                c = client()
                q(c, "SET lock_timeout = '20s'")
            n += 1
            name, how, query = rnd.choice(VIEWS)
            query = QUERY[name]
            if rnd.random() < 0.3:
                c.query("BEGIN")
            if rnd.random() < 0.4:
                # What the views stand on changes its shape.
                col, v = "z%d" % n, rnd.choice(sorted(QUERY))
                renamed[col] = v
                for sql in rnd.choice([["ALTER TABLE edge ADD COLUMN %s int DEFAULT 5" % col, "UPDATE edge SET %s = w" % col, "ALTER TABLE edge DROP COLUMN %s" % col],
                                       ["CREATE INDEX %s ON edge(b)" % col, "DROP INDEX %s" % col],
                                       ["REFRESH MATERIALIZED VIEW %s" % v],
                                       ["ALTER MATERIALIZED VIEW %s RENAME TO %s" % (v, col), "ALTER MATERIALIZED VIEW %s RENAME TO %s" % (col, v)],
                                       ["ALTER TABLE node ALTER COLUMN name TYPE varchar"], ["ALTER TABLE node ALTER COLUMN name TYPE text"],
                                       ["ALTER TABLE node RENAME COLUMN g TO %s" % col, "ALTER TABLE node RENAME COLUMN %s TO g" % col]]):
                    err = None
                    for _ in range(100):            # what was begun is ended, though it is cancelled
                        _, err = c.query(sql)
                        if not err or err.fields.get("C") != "57014":
                            break
                    note("the shape" if not err else "the shape: " + err.fields.get("C"))
                    if err and err.fields.get("C") not in EXPECTED | {"0A000", "2BP01"}:
                        wrong("%s: %s" % (sql, err.fields))
                    look(c, "after " + sql)
                c.query("COMMIT")
                c.query("ROLLBACK")
                continue
            _, err = c.query(make("x%d" % n, how, query if name != "v_over" else "SELECT a, count(*) AS n FROM v_reach GROUP BY a"))
            if err:
                if err.fields.get("C") not in EXPECTED:
                    wrong("a view made: %s" % err.fields)
                note("made: " + err.fields.get("C", "?"))
                c.query("ROLLBACK")
                continue
            note("a view made")
            for _ in range(rnd.randint(1, 3)):
                res, err = c.query(differs("x%d" % n, query))
                if not err and rows_of(res)[0][1] != "0":
                    wrong("a view made meanwhile differs: %s" % rows_of(res))
                time.sleep(rnd.random() * 0.05)
            c.query(rnd.choice(["COMMIT", "ROLLBACK"]))
            c.query("DROP MATERIALIZED VIEW IF EXISTS x%d" % n)
        except (OSError, EOFError, RuntimeError):
            note("connection lost")
            c = None


# A view that is computed, asked by constants, while it is replaced.
COMPUTED = [".table edge(a, b) .decl r(a: number, b: number) r(a, b) :- edge(a, b). r(a, c) :- r(a, b), edge(b, c). .output r",
            ".table edge(a, b) .decl r(a: number, b: number) r(a, b) :- edge(a, b). r(a, c) :- edge(a, b), r(b, c). .output r",
            ".table edge(a, b) .decl r(a: number, b: number) r(a, b) :- edge(a, b). r(a, c) :- r(a, b), r(b, c). r(-1, x) :- edge(x, _). .output r"]


def asker(i, stop):
    rnd = random.Random(SEED * 1000 + 400 + i)
    c = None
    while not stop.is_set():
        try:
            if c is None:
                c = client()
                q(c, "PREPARE ask(int) AS SELECT count(*) FROM ((SELECT b FROM c_reach WHERE a = $1 EXCEPT ALL (SELECT b FROM (%s) q WHERE a = $1)) "
                     "UNION ALL (SELECT b FROM (%s) q WHERE a = $1 EXCEPT ALL SELECT b FROM c_reach WHERE a = $1)) d" % (REACH, REACH))
            if rnd.random() < 0.1:
                _, err = c.query("CREATE OR REPLACE VIEW c_reach AS DATALOG $$ %s $$" % rnd.choice(COMPUTED))
                if err and err.fields.get("C") not in EXPECTED:
                    wrong("a view replaced: %s" % err.fields)
                note("a view replaced")
            res, err = c.query("EXECUTE ask(%d)" % rnd.randrange(NODES))
            if err and err.fields.get("C") not in EXPECTED:
                wrong("a view asked: %s" % err.fields)
            if not err and rows_of(res) != [["0"]]:
                wrong("a computed view asked differs by %s rows" % rows_of(res))
            note("asked" if not err else "asked: " + err.fields.get("C"))
        except (OSError, EOFError, RuntimeError):
            note("connection lost")
            c = None


def signaller(stop):
    rnd = random.Random(SEED * 1000 + 300)
    try:
        c = client()
        while not stop.is_set():
            pids = [r[0] for r in q(c, "SELECT pid FROM pg_stat_activity WHERE state = 'active' AND pid <> pg_backend_pid()")]
            if pids:
                f = "pg_terminate_backend" if rnd.random() < 0.15 else "pg_cancel_backend"
                q(c, "SELECT %s(%s)" % (f, rnd.choice(pids)))
                note(f)
            time.sleep(rnd.random() * 0.06)
    except (OSError, EOFError, RuntimeError) as e:
        if not stop.is_set() and server.p.poll() is None:
            note("the signaller ended: %s" % str(e)[:100])


def after(where):
    c = client()
    # What the kill came between.
    for (name,) in q(c, "SELECT matviewname FROM pg_matviews WHERE matviewname LIKE 'z%'"):
        q(c, "ALTER MATERIALIZED VIEW %s RENAME TO %s" % (name, renamed[name]))
    for table, col in q(c, "SELECT attrelid::regclass, attname FROM pg_attribute WHERE attrelid IN ('node'::regclass, 'edge'::regclass) AND attname LIKE 'z%' AND NOT attisdropped"):
        q(c, "ALTER TABLE node RENAME COLUMN %s TO g" % col if table == "node" else "ALTER TABLE edge DROP COLUMN %s" % col)
    if not look(c, where):
        wrong("%s: the views are not to be looked at" % where)
    have = {r[0] for r in q(c, "SELECT s FROM log")}
    if set(acked) - have:
        wrong("%s: commits that were told are lost: %s" % (where, sorted(set(acked) - have)[:5]))
    if have - set(sent):
        wrong("%s: transactions that were rolled back are there: %s" % (where, sorted(have - set(sent))[:5]))
    # The circuit goes on from what it has.
    rnd = random.Random(7)
    for _ in range(10):
        c.query(change(rnd))
        look(c, where + ", and a statement more")
    # Which it took from the store, not from the tables.
    for tables, state, unused in q(c, "SELECT from_tables, from_state, unused FROM memoria_view_circuit"):
        note("the circuit from the store" if state != "0" and tables == "0" else "the circuit from the tables: %s" % unused)
    left = q(c, "SELECT matviewname FROM pg_matviews WHERE matviewname LIKE 'x%'")
    for (v,) in left:
        q(c, "DROP MATERIALIZED VIEW " + v)
    c.terminate()


server = Server()
c = client()
q(c, TABLES)
for v in VIEWS:
    q(c, make(*v))
q(c, "CREATE VIEW c_reach AS DATALOG $$ %s $$" % COMPUTED[0])
look(c, "made")
c.terminate()
for k in range(KILLS + 1):
    stop = threading.Event()
    threads = [threading.Thread(target=writer, args=(i + 100 * k, stop)) for i in range(6)]
    threads += [threading.Thread(target=reader, args=(i + 100 * k, stop)) for i in range(4)]
    threads += [threading.Thread(target=asker, args=(i + 100 * k, stop)) for i in range(2)]
    threads += [threading.Thread(target=maker, args=(k, stop)), threading.Thread(target=signaller, args=(stop,))]
    for t in threads:
        t.start()
    time.sleep(DURATION / (KILLS + 1) * random.Random(SEED + k).uniform(0.7, 1.3))
    if k < KILLS:
        # A memory store is written when the server ends: that one is asked to.
        server.p.send_signal(signal.SIGTERM if STORE == "memory" else signal.SIGKILL)
        server.p.wait(120)
        note("killed")
    stop.set()
    for t in threads:
        t.join(150)
        if t.is_alive():
            wrong("a session waits without end")
    if k < KILLS:
        server = Server()
    after("after a kill" if k < KILLS else "at the end")
    if errors:
        break
server.p.terminate()
try:
    server.p.wait(timeout=120)
except subprocess.TimeoutExpired:
    server.p.kill()
    wrong("the server did not stop in 120 s")
if server.p.returncode != 0:
    wrong("the server's exit code %s" % server.p.returncode)
server.err.seek(0)
said = server.err.read()
if "WARNING: ThreadSanitizer" in said:
    wrong("%d ThreadSanitizer reports:\n%s" % (said.count("WARNING: ThreadSanitizer"), said[said.index("WARNING: ThreadSanitizer"):][:5000]))
print("counts:", sorted(counts.items(), key=str))
for k in ("committed", "look", "a view made", "PREPARE refused", "the shape", "asked", "a view replaced"):
    if not counts.get(k):
        wrong("the load did not run: no '%s'" % k)
if errors:
    print("%d FAILED:\n%s" % (len(errors), "\n".join(errors[:12])))
    print(said[-2000:])
    sys.exit(1)
shutil.rmtree(WORK, ignore_errors=True)
print("ok")
