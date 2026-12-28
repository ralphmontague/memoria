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

# Actors in msqld (docs/reeve-actors-design.md, 8): sessions on four threads make them, send, call and ask;
# actions run in the database with their module's owner's rights; states and timers outlive a stop, and what
# was answered outlives SIGKILL; RENAME and DROP DATABASE take the actors' directory along, also when a crash
# cut them short; a stop does not wait for a long action. SIGKILL under load: messages go with their
# transactions, once, and an action that may not be done twice is not. SIGKILL while modules are defined anew:
# their actors have the version that the catalog has, and a message is taken by no older one than it was sent to.
# A step without an end is ended by --actor-step-limit, and a stop does not wait for one.
#
#   actors_test.py MSQLD WORKDIR

import os
import shutil
import signal
import subprocess
import sys
import threading
import time

MSQLD, WORK = sys.argv[1], sys.argv[2]

_src = open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "msqld_test.py")).read()
_ns = {"__name__": "msqld_actors_client"}
_argv = sys.argv
sys.argv = [_argv[0], MSQLD, WORK]
exec(compile(_src[:_src.rindex("\nmain()")], "msqld_test.py", "exec"), _ns)
sys.argv = _argv
Client, rows_of, check, failures = _ns["Client"], _ns["rows_of"], _ns["check"], _ns["failures"]

shutil.rmtree(WORK, ignore_errors=True)
os.makedirs(WORK)
DATA = os.path.join(WORK, "data")


MODULE = """create or replace module as $reeve$module m;
pub actor box {
    pub event add(n: int);
    pub event later(after: interval, n: int);
    pub event slow();
    event kept(n: int);
    pub state had(n: int);
    pub state wrote(n: int, who: text);
    timer due(at: timestamptz, n: int);
    on add(n) {
        if n < 0 { reject("less than nothing"); }
        sql insert into had values ($n);
        do keep(n);
        reply(value(sql select count(*) from had));
    }
    on later(after, n) { sql insert into due values (now() + $after, $n); }
    on due(at, n) { sql insert into had values ($n); }
    on slow() { do sleep(); }
    on kept(n) { sql insert into wrote values ($n, 'x'); }
    do keep(n: int) once {
        sql insert into kept values (${self as text}, $n, current_user);
        send self.kept(n);
    }
    do sleep() once { let x = value(sql select pg_sleep(100)::text); }
    pub fn total() -> int { return coalesce(value(sql select sum(n) from had), 0); }
}
pub task add(b: actor, n: int) -> int { return call b.add(n); }
pub task made(n: int) -> actor {
    let b = box.new();
    call b.add(n);
    return b;
}
$reeve$"""


class Server:
    def __init__(self, *args, where=("--data", DATA)):
        self.p = subprocess.Popen([MSQLD, "--superuser-for-unknown", "--listen", "127.0.0.1:0", "--threads", "4", "--actor-shards", "3", *where, *args],
                                  stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        line = self.p.stdout.readline()
        if "listening on" not in line:
            self.port, self.err = 0, self.p.stderr.read()
            self.p.wait(timeout=10)
            return
        self.port = int(line.split("127.0.0.1:")[1].split(",")[0])

    def stop(self):
        self.p.send_signal(signal.SIGTERM)
        code = self.p.wait(timeout=60)
        self.err = self.p.stderr.read()
        check(code == 0, "msqld exits 0 at SIGTERM (was %s): %s" % (code, self.err))

    def kill(self):
        self.p.kill()
        self.p.wait()


def load(threads, enough, seconds):
    """The threads run till they have done `enough`, however slow the server is, and for `seconds` more."""
    for t in threads:
        t.start()
    end = time.time() + 30
    while not enough() and time.time() < end and all(t.is_alive() for t in threads):
        time.sleep(0.01)
    time.sleep(seconds)


def connect(server, db="postgres", user="postgres"):
    return Client(server.port, user=user, params={"database": db})


def q(c, sql):
    res, err = c.query(sql)
    check(err is None, "%s: %s" % (sql[:200], err and err.fields))
    return rows_of(res) if err is None else []


def define(c, text=MODULE):
    _, err = c.query(text)
    if err:
        sys.stderr.write("the module is refused: %s\n" % err.fields)
        os._exit(1)


def one(c, sql):
    r = q(c, sql)
    return r[0][0] if r else None


def error(c, sql):
    _, err = c.query(sql)
    return (err.fields.get("C"), err.fields.get("M")) if err else None


def extended(c, sql):
    c.parse(sql)
    c.bind()
    c.execute()
    res, err = c.sync()
    return rows_of(res) if err is None else [], err


def soon(what, fn, seconds=20):
    end = time.time() + seconds
    got = fn()
    while not got and time.time() < end:
        time.sleep(0.02)
        got = fn()
    check(got, "%s: not within %d s" % (what, seconds))




def basics(s):
    c = connect(s)
    q(c, "create table kept (actor text, n int, who text)")
    define(c)
    check(not c.notices, "a definition says nothing: %s" % c.notices)
    check(one(c, "select count(*) from m.box_had") == "0" and not os.path.exists(os.path.join(DATA, "postgres.actors")), "no actors, no directory")
    a = one(c, "select m.box_new()")
    check(os.path.exists(os.path.join(DATA, "postgres.actors", "shards.data")), "the directory is made with the first actor")
    q(c, "select m.box_add('%s', 1)" % a)
    q(c, "insert into m.box_add values ('%s', 2), ('%s', 3)" % (a, a))
    check(one(c, "select sum(n) from m.box_had where actor = '%s'" % a) == "6", "a state read")
    check(one(c, "select m.box_total('%s')" % a) == "6", "a function asked")
    soon("the actions wrote", lambda: one(c, "select count(*) from kept") == "3")
    soon("and told their actor", lambda: one(c, "select count(*) from m.box_wrote where actor = '%s'" % a) == "3")

    # Another session, on another thread; in a transaction.
    d = connect(s)
    q(d, "begin")
    q(d, "select m.box_add('%s', 10)" % a)
    check(one(c, "select m.box_total('%s')" % a) == "6", "not before the commit")
    q(d, "commit")
    check(one(d, "select m.box_total('%s')" % a) == "16", "after the commit")
    q(d, "begin; select m.box_add('%s', 100); rollback" % a)
    check(one(d, "select m.box_total('%s')" % a) == "16", "not after a rollback")

    # A task's call, with both protocols.
    q(c, "call m.add('%s', 4)" % a)
    check(one(c, "select m.box_total('%s')" % a) == "20", "a call")
    check(error(c, "call m.add('%s', -1)" % a) == ("P0001", "less than nothing"), "the error of a call: %s" % (error(c, "call m.add('%s', -1)" % a),))
    check(error(c, "begin; call m.add('%s', 1)" % a)[0] == "2D000", "a call in a transaction")
    q(c, "rollback")
    rows, err = extended(c, "call m.add('%s', 5)" % a)
    check(err is None, "a call by the extended protocol: %s" % (err and err.fields))
    rows, err = extended(c, "select m.box_total('%s')" % a)
    check(err is None and rows and rows[0][0] == "25", "asked by the extended protocol: %s %s" % (rows, err and err.fields))
    check(error(c, "select m.box_total('00000000-0000-0000-0000-000000000000')")[1] == "there is no such actor", "no such actor")

    # A task that waits, or only reads, holds nobody's write up; what it does in a transaction is not lost.
    q(c, "create table n (x int); insert into n values (0); create sequence s")
    q(c, """create module w as $reeve$module w;
use m;
pub task waits(b: actor) -> int { call b.add(6); let x = value(sql select x from n); let p = value(sql select pg_sleep(1.5)::text); return value(sql select x from n); }
pub task adds() { for i in 0..20 { transaction { let x = value(sql select x from n); sql update n set x = ${x + 1}; } } }
pub task next() -> int { let p = value(sql select pg_sleep(0.3)::text); return value(sql select nextval('s')); }
$reeve$""")
    got = []
    t = threading.Thread(target=lambda: got.append(q(connect(s), "call w.waits('%s')" % a)))
    begun = time.time()
    t.start()
    time.sleep(0.5)
    q(c, "update n set x = 100")
    check(time.time() - begun < 1.4, "a write while a task waits: %.1f s" % (time.time() - begun))
    t.join()
    check(one(c, "select x from n") == "100", "and the task has not undone it")
    ts = [threading.Thread(target=lambda: q(connect(s), "call w.adds()")) for _ in range(4)] + [threading.Thread(target=lambda: q(connect(s), "call w.next()")) for _ in range(4)]
    for t in ts:
        t.start()
    for t in ts:
        t.join()
    check(one(c, "select x from n") == "180", "transactions of tasks side by side: %s" % one(c, "select x from n"))

    # Many at once.
    b = one(c, "select m.box_new()")
    wrong = []

    def caller(i):
        x = connect(s)
        for k in range(25):
            _, e = x.query("call m.add('%s', %d)" % (b if k % 2 else a, 100 + i * 25 + k))      # a state is a set of rows
            if e:
                wrong.append(e.fields)
        x.terminate()

    all_ = [threading.Thread(target=caller, args=(i,)) for i in range(12)]
    for t in all_:
        t.start()
    for t in all_:
        t.join()
    check(not wrong, "calls of many sessions: %s" % wrong[:3])
    check(one(c, "select m.box_total('%s') + m.box_total('%s')" % (a, b)) == str(25 + 6 + sum(range(100, 400))), "every call was counted")
    soon("every action ran once", lambda: one(c, "select count(*) from kept where n <> 6") == "306")
    d.terminate()
    c.terminate()
    return a


def rights(s):
    c = connect(s)
    q(c, "create role clerk login; create role guest login")
    q(c, "create schema own authorization clerk; create table own.kept (actor text, n int, who text); alter table own.kept owner to clerk")
    q(c, "grant create on database postgres to clerk")
    k = connect(s, user="clerk")
    q(k, "set search_path = own")
    define(k, MODULE.replace("module m;", "module mine;").replace("into kept", "into own.kept"))
    a = one(k, "select mine.box_new()")
    q(k, "select mine.box_add('%s', 1)" % a)
    soon("the owner's action", lambda: [tuple(r) for r in q(c, "select n, who from own.kept")] == [("1", "clerk")])
    g = connect(s, user="guest")
    check(error(g, "select mine.box_add('%s', 1)" % a) == ("42501", "permission denied for schema mine"), "a guest: %s" % (error(g, "select mine.box_add('%s', 1)" % a),))
    q(k, "grant usage on schema mine to guest; grant select on mine.box_had to guest")
    check(one(g, "select sum(n) from mine.box_had") == "1", "a guest that may read")
    for x in (c, k, g):
        x.terminate()


def lives(s, a):
    """What outlives a stop and a kill."""
    c = connect(s)
    before = int(one(c, "select m.box_total('%s')" % a))
    q(c, "select m.box_later('%s', '2 seconds', 1000)" % a)
    check(one(c, "select m.box_total('%s')" % a) == str(before), "not yet")
    q(c, "select m.box_slow('%s')" % a)
    time.sleep(0.3)
    c.terminate()
    begun = time.time()
    s.stop()
    check(time.time() - begun < 10, "a stop with a long action took %.1f s" % (time.time() - begun))
    time.sleep(1.5)
    s = Server()
    c = connect(s)
    soon("the timer after a start", lambda: one(c, "select m.box_total('%s')" % a) == str(before + 1000))
    n = 0
    for k in range(5000, 5030):
        q(c, "call m.add('%s', %d)" % (a, k))
        n += k
    s.kill()
    s = Server()
    c = connect(s)
    check(one(c, "select m.box_total('%s')" % a) == str(before + 1000 + n), "calls that were answered outlive SIGKILL")
    q(c, "call m.add('%s', 1)" % a)
    c.terminate()
    return s


CRASH = """create or replace module as $reeve$module k;
pub actor book {
    pub event paid(id: int);
    pub event work(from_n: int, to_n: int, how: text);
    pub state got(id: int, times: int);
    pub state unsure(n: int);
    on paid(id) {
        if value(sql select count(*) from got where id = $id) == 0 { sql insert into got values ($id, 1); }
        else { sql update got set times = times + 1 where id = $id; }
    }
    on work(from_n, to_n, how) {
        for n in from_n..to_n + 1 {
            if how == "long" { do long(n); }
            if how == "short" { do short(n); }
            if how == "again" { do again(n); }
        }
    }
    on long.unknown(n) { sql insert into unsure values ($n); }
    on short.unknown(n) { sql insert into unsure values ($n); }
    do long(n: int) once { sql insert into began values ($n); let x = value(sql select pg_sleep(100)::text); }
    do short(n: int) once { sql insert into did values ($n); }
    do again(n: int) retry 3 {
        sql insert into began values ($n);
        let x = value(sql select pg_sleep(case when count(*) > 1 then 0 else 100 end)::text from began where n = $n);
        sql insert into did values ($n);
    }
}
$reeve$"""


def crashes(s):
    """SIGKILL while transactions send and actions run (docs/reeve-actors-design.md, 8)."""
    c = connect(s)
    define(c, CRASH)
    q(c, "create table orders (id int primary key); create table began (n int); create table did (n int)")
    a, b = one(c, "select k.book_new()"), one(c, "select k.book_new()")
    told = {}

    def pays(s, who, first, writes):
        """Transactions with a message for each of two actors, until the server is gone."""
        try:
            c = connect(s)
            for i in range(first, first + 100000):
                if writes and i % 5 == 0:
                    sql = "begin; insert into orders values (%d); insert into k.book_paid values ('%s', %d), ('%s', %d); rollback" % (i, a, i, b, i)
                else:
                    sql = "begin; %s; insert into k.book_paid values ('%s', %d); select k.book_paid('%s', %d); commit" % ("insert into orders values (%d)" % i if writes else "select 1", a, i, b, i)
                if not writes:       # an INSERT takes the database's writer
                    sql = "begin; select k.book_paid('%s', %d); select k.book_paid('%s', %d); commit" % (a, i, b, i)
                _, err = c.query(sql)
                if err:
                    check(False, "a payment: %s" % err.fields)
                    return
                if not (writes and i % 5 == 0):
                    told[who].append(i)
        except (OSError, EOFError, AssertionError, IndexError, ConnectionError):
            pass

    def ids(c, actor):
        return sorted(int(r[0]) for r in q(c, "select id from k.book_got where actor = '%s'" % actor))

    for round in range(3):
        n = 1000 * round
        if round:
            c = connect(s)
        # Eight long ones have all the places; the others wait.
        q(c, "select k.book_work('%s', %d, %d, 'long')" % (a, n + 1, n + 7))
        q(c, "select k.book_work('%s', %d, %d, 'again')" % (b, n + 20, n + 20))
        soon("the long actions run", lambda: one(c, "select count(*) from began where n > %d" % n) == "8")
        q(c, "select k.book_work('%s', %d, %d, 'short')" % (a, n + 100, n + 119))
        threads = []
        for t in range(6):
            who = (round, t)
            told[who] = []
            threads.append(threading.Thread(target=pays, args=(s, who, 1000000 * (6 * round + t + 1), t < 3)))
        load(threads, lambda: all(told[(round, t)] for t in range(6)), 0.7)
        s.kill()
        for t in threads:
            t.join()
        s = Server()
        c = connect(s)
        orders = set(int(r[0]) for r in q(c, "select id from orders"))
        written = sum((told[w] for w in told if w[1] < 3), [])
        alone = sum((told[w] for w in told if w[1] >= 3), [])
        check(all(told[(round, t)] for t in range(6)), "all of them got something done: %s" % {w: len(told[w]) for w in told})
        soon("the actors have the same", lambda: ids(c, a) == ids(c, b))
        got = set(ids(c, a))
        check(set(written) <= orders, "commits that were answered are there")
        check(orders == set(i for i in got if i // 1000000 % 6 in (1, 2, 3)), "an actor has a message if the transaction is there: %s" %
              sorted(orders ^ set(i for i in got if i // 1000000 % 6 in (1, 2, 3)))[:10])
        check(set(alone) <= got, "and those that wrote nothing: %s" % sorted(set(alone) - got)[:10])
        check(one(c, "select count(*) from k.book_got where times <> 1") == "0", "each came once")
        soon("a try of which nobody knows is told of", lambda: q(c, "select n from k.book_unsure where n > %d order by n" % n) == [[str(n + i)] for i in range(1, 8)])
        soon("one that may be tried again is", lambda: one(c, "select count(*) from did where n = %d" % (n + 20)) == "1")
        soon("those that had not begun are done once", lambda: [tuple(r) for r in q(c, "select n, count(*) from did where n between %d and %d group by n order by n" % (n + 100, n + 119))]
             == [(str(n + i), "1") for i in range(100, 120)])
        check(one(c, "select count(*) from reeve_refused where module = 'k'") == "0", "nothing was refused")
    q(c, "drop module k; drop table orders, began, did")
    c.terminate()
    return s


def version(n):
    """Rows are in a state of another name in each version, and say which one took the message."""
    now, was = "s%d" % (n % 2), "s%d" % ((n + 1) % 2)
    return """create or replace module as $reeve$module v;
pub actor box {
    pub event put(id: int);
    state %s(id: int, by: int, seen: int);
    on put(id) {
        if exists(sql select 1 from %s where id = $id) { sql update %s set seen = seen + 1 where id = $id; }
        else { sql insert into %s values ($id, %d, 1); }
    }
    on upgrade(%s) { for r in %s { sql insert into %s values (${r.id}, ${r.by}, ${r.seen}); } }
    pub fn version() -> int { return %d; }
    pub fn all() { return rows(sql select id, by, seen from %s); }
}
$reeve$""" % (now, now, now, now, n, was, was, now, n, now)


def versions(s):
    """SIGKILL while new versions of a module come to its actors, which take messages (docs/reeve-actors-design.md, 9)."""
    c = connect(s)
    q(c, version(1))
    q(c, "create table boxes as select v.box_new() as a from generate_series(1, 40)")
    boxes = [r[0] for r in q(c, "select a from boxes")]
    done, told, last = [1], [], [0]

    def defines(s):
        try:
            c = connect(s)
            while True:
                n = last[0] = last[0] + 1
                if n % 3 == 0:                  # and a message that is its first
                    text = "begin; %s; select v.box_put('%s', %d); commit" % (version(n), boxes[n % 40], 100000000 + n)
                else:
                    text = version(n)
                _, err = c.query(text)
                if err:
                    check(False, "a version: %s" % err.fields)
                    return
                done[0] = n
                if n % 3 == 0:
                    told.append((100000000 + n, n))
        except (OSError, EOFError, AssertionError, IndexError, ConnectionError):
            pass

    def sends(s, first):
        try:
            c = connect(s)
            q(c, "set actor_send = %s" % ("transactional" if first % 2 else "async"))
            for i in range(first, first + 1000000):
                since = done[0]
                _, err = c.query("select v.box_put('%s', %d)" % (boxes[i % 40], i))
                if err:
                    check(False, "a message to an actor with a new version: %s" % err.fields)
                    return
                if first % 2:
                    told.append((i, since))
                else:
                    time.sleep(0.002)               # nothing holds such a sender back, and all others would wait behind its messages
        except (OSError, EOFError, AssertionError, IndexError, ConnectionError):
            pass

    last[0] = 1
    for round in range(4):
        threads = [threading.Thread(target=defines, args=(s,))] + [threading.Thread(target=sends, args=(s, 1000001 * (4 * round + t + 1))) for t in range(4)]
        was, had = done[0], len(told)
        load(threads, lambda: done[0] >= was + 2 and len(told) >= had + 6, 0.5 + 0.2 * round)
        s.kill()
        for t in threads:
            t.join()
        s = Server()
        c = connect(s)
        now = [int(r[0]) for r in q(c, "select distinct v.box_version(a) from boxes")]
        check(len(now) == 1 and now[0] in (last[0], done[0]), "all actors have the version of the catalog: %s, and %s was the last told, %s tried" % (now, done[0], last[0]))
        rows = {}
        for r in q(c, "select (x->>'id')::int, (x->>'by')::int, (x->>'seen')::int from boxes, jsonb_array_elements(v.box_all(a)) x"):
            check(int(r[0]) not in rows and r[2] == "1", "a message came once: %s" % r)
            rows[int(r[0])] = int(r[1])
        lost = [x for x in told if x[0] not in rows]
        check(not lost, "messages that were answered are there: %s" % lost[:10])
        early = [(i, since, rows[i]) for i, since in told if i in rows and rows[i] < since]
        check(not early, "a message sent after a version's COMMIT is taken by it (S8): %s" % early[:10])
        check(one(c, "select count(*) from reeve_refused where module = 'v'") == "0", "nothing was refused: %s" % q(c, "select event, why from reeve_refused limit 3"))
        done[0] = last[0] = now[0]
    check(last[0] > 5 and len(told) > 20, "%d versions, %d messages" % (last[0], len(told)))
    q(c, "drop module v; drop table boxes")
    c.terminate()
    return s


def databases(s):
    def there(name):
        return os.path.exists(os.path.join(DATA, name))

    c = connect(s)
    q(c, "create database one")
    o = connect(s, "one")
    q(o, "create table kept (actor text, n int, who text)")
    define(o)
    a = one(o, "select m.box_new()")
    q(o, "call m.add('%s', 7)" % a)
    o.terminate()
    q(c, "create database copy template one")
    x = connect(s, "copy")
    check(one(x, "select count(*) from m.box_had") == "0", "a copy has no actors")
    check(error(x, "select m.box_total('%s')" % a)[1] == "there is no such actor", "nor this one")
    x.terminate()
    q(c, "alter database one rename to two")
    check(there("two.actors") and not there("one.actors"), "the directory renamed")
    o = connect(s, "two")
    check(one(o, "select m.box_total('%s')" % a) == "7", "the actors under the new name")
    o.terminate()
    # As a crash would leave them.
    s.stop()
    os.rename(os.path.join(DATA, "two.actors"), os.path.join(DATA, "two%to%three.actors"))
    s = Server()
    o = connect(s, "two")
    check(one(o, "select m.box_total('%s')" % a) == "7", "a RENAME cut before the file's")
    o.terminate()
    s.stop()
    os.rename(os.path.join(DATA, "two.actors"), os.path.join(DATA, "two%to%three.actors"))
    os.rename(os.path.join(DATA, "two.mdb"), os.path.join(DATA, "three.mdb"))
    s = Server()
    o = connect(s, "three")
    check(one(o, "select m.box_total('%s')" % a) == "7", "a RENAME cut after the file's")
    o.terminate()
    s.stop()
    os.rename(os.path.join(DATA, "three.actors"), os.path.join(DATA, "three%gone.actors"))
    s = Server()
    o = connect(s, "three")
    check(one(o, "select m.box_total('%s')" % a) == "7", "a DROP cut before the file's")
    c = connect(s)
    q(c, "drop database three with (force)")
    check(not [f for f in os.listdir(DATA) if f.startswith("three")], "nothing is left of a dropped database: %s" % os.listdir(DATA))
    s.stop()
    os.mkdir(os.path.join(DATA, "three%gone.actors"))
    s = Server()
    check(not there("three%gone.actors"), "a DROP cut after the file's")
    os.mkdir(os.path.join(DATA, "four.actors"))
    c = connect(s)
    check(error(c, "create database four")[0] == "58P02", "a directory that is somebody's")
    c.terminate()
    return s


def refused():
    s = Server(where=())
    c = connect(s)
    q(c, "create table kept (actor text, n int, who text)")
    define(c)
    check(error(c, "select m.box_new()")[0] == "0A000", "a database in memory")
    c.terminate()
    s.stop()
    file = os.path.join(WORK, "alone.mdb")
    s = Server("--store", "swmr", where=("--db", file))
    c = connect(s, "alone")
    q(c, "create table kept (actor text, n int, who text)")
    define(c)
    a = one(c, "select m.box_new()")
    q(c, "call m.add('%s', 1)" % a)
    q(c, "select memoria_branch('b')")
    b = connect(s, "alone/b")
    check(error(b, "select m.box_new()")[0] == "0A000", "a branch: %s" % (error(b, "select m.box_new()"),))
    b.terminate()
    c.terminate()
    s.stop()
    os.remove(file)
    s = Server(where=("--db", file))
    check(s.port == 0 and "has the actors of another database" in s.err, "a new file beside old actors: %s" % s.err)


# A step without an end ends by the server's limit, and the shard's other actors go on; a stop does not wait for one.
def limits():
    where = ("--data", os.path.join(WORK, "limits"))
    text = """create module as $reeve$module e;
pub actor a {
    pub event ends(); pub event add();
    pub state had(n: int);
    on ends() { sql insert into had values (-1); let n = 0; while true { n = n + 1; } }
    on add() { sql insert into had select count(*) + 1 from had; reply(value(sql select count(*) from had)); }
}
pub task ends(x: actor) { call x.ends(); }
pub task add(x: actor) { call x.add(); }
$reeve$"""
    s = Server("--actor-step-limit", "400", where=where)
    c = connect(s)
    define(c, text)
    all = [one(c, "select e.a_new()") for _ in range(6)]      # two of each shard
    a = all[0]
    t = time.time()
    was = error(c, "call e.ends('%s')" % a)
    check(was == ("57014", "the step took longer than 400 ms, and was ended") and time.time() - t < 20, "a step without an end: %s, %.1f s" % (was, time.time() - t))
    for x in reversed(all):
        q(c, "call e.add('%s')" % x)
    check(q(c, "select n from e.a_had") == [["1"]] * 6, "all go on, and nothing is left of the step: %s" % q(c, "select n from e.a_had"))
    s.stop()
    s = Server("--actor-step-limit", "0", where=where)
    c = connect(s)
    def waits():                                               # its message is there with the step's transaction
        try:
            c.query("select e.a_ends('%s')" % a)
        except (EOFError, OSError):
            pass
    sender = threading.Thread(target=waits)
    sender.start()
    time.sleep(0.5)
    t = time.time()
    s.stop()
    sender.join()
    check(time.time() - t < 10, "a stop waits for a step without an end: %.1f s" % (time.time() - t))


def main():
    s = Server()
    a = basics(s)
    rights(s)
    s = lives(s, a)
    s = crashes(s)
    s = versions(s)
    s = databases(s)
    s.stop()
    refused()
    limits()
    if failures:
        sys.exit(1)
    print("ok")


main()
