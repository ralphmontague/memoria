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

# Calls of services over HRPC (docs/reeve-services-design.md, "SV3 in detail", "SV4 in detail"), with
# msqld_test_service as the service (service.cpp says what it can be told). The transports and their certificates;
# V2: a line that breaks after any number of bytes, and `failed` only when the service has done nothing; V3: a
# hundred actions wait and others work; V5: services that answer wrong, never or without end; V7: a cancel; and
# the same with streams, for which V8 is there: what is read is a beginning of what was sent, and all of it when
# there is no error. The parts run side by side, each with a database of its own.
#
#   services_test.py MSQLD SERVICE WORKDIR [PART ..]

import itertools
import os
import shutil
import signal
import socket
import subprocess
import sys
import threading
import time
import traceback

MSQLD, SERVICE, WORK, PARTS = sys.argv[1], sys.argv[2], sys.argv[3], sys.argv[4:]

_src = open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "msqld_test.py")).read()
_ns = {"__name__": "msqld_services_client"}
_argv = sys.argv
sys.argv = [_argv[0], MSQLD, WORK]
exec(compile(_src[:_src.rindex("\nmain()")], "msqld_test.py", "exec"), _ns)
sys.argv = _argv
Client, rows_of, check, failures = _ns["Client"], _ns["rows_of"], _ns["check"], _ns["failures"]

shutil.rmtree(WORK, ignore_errors=True)
os.makedirs(WORK)

started = []
told = {}
_ports = threading.Lock()
_given = set()


def free_port(kind=socket.SOCK_STREAM):
    with _ports:
        while True:
            with socket.socket(socket.AF_INET, kind) as x:
                x.bind(("127.0.0.1", 0))
                p = x.getsockname()[1]
            if p not in _given:
                _given.add(p)
                return p


class Service:
    """msqld_test_service on a port of TCP, or on what `ports` says."""

    def __init__(self, *args, ports=("port",), port=None, again=3):
        self.ports = {k: free_port(socket.SOCK_DGRAM if k in ("h3", "quic") else socket.SOCK_STREAM) for k in ports}
        if port:
            self.ports["port"] = port
        given = [x for k, v in self.ports.items() for x in ("--" + k, str(v))]
        self.p = subprocess.Popen([SERVICE, *given, *args], stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)
        started.append(self.p)
        line = self.p.stdout.readline()
        if line != "ready\n" and not port and again:
            # Somebody has taken one of the ports since they were found free.
            return self.__init__(*args, ports=ports, again=again - 1)
        check(line == "ready\n", "the service has started: %r" % line)
        self.port = self.ports.get("port")

    def kill(self):
        self.p.kill()
        self.p.wait()


class Server:
    """msqld; `modules`: where it says that its modules are served, "tcp://127.0.0.1:PORT" .."""

    def __init__(self, name, *args, unknown=True):
        self.p = subprocess.Popen([MSQLD, *(["--superuser-for-unknown"] if unknown else []), "--listen", "127.0.0.1:0", "--threads", "2", "--actor-shards", "2",
                                   "--data", os.path.join(WORK, name), *args], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        started.append(self.p)
        self.modules = []
        line = self.p.stdout.readline()
        while line.startswith("msqld: modules on "):
            self.modules.append(line.split()[-1])
            line = self.p.stdout.readline()
        if "listening on" not in line:
            sys.stderr.write("msqld does not start: %s\n" % self.p.stderr.read())
            os._exit(1)
        self.port = int(line.split("127.0.0.1:")[1].split(",")[0])
        c = connect(self)
        q(c, "create table if not exists out (k text primary key, v text)")
        c.terminate()

    def stop(self, most=20):
        t = time.time()
        self.p.send_signal(signal.SIGTERM)
        code = self.p.wait(timeout=60)
        check(code == 0, "msqld exits 0 at SIGTERM (was %s): %s" % (code, self.p.stderr.read()))
        check(time.time() - t < most, "a stop took %.1f s" % (time.time() - t))


def connect(server, user="postgres"):
    return Client(server.port, user=user, params={"database": "postgres"})


def q(c, sql):
    res, err = c.query(sql)
    check(err is None, "%s: %s" % (sql[:200], err and err.fields))
    return rows_of(res) if err is None else []


def define(c, text):
    _, err = c.query(text)
    if err:
        raise RuntimeError("a definition is refused: %s" % err.fields)


def one(c, sql):
    r = q(c, sql)
    return r[0][0] if r else None


def error(c, sql):
    _, err = c.query(sql)
    return (err.fields.get("C"), err.fields.get("M")) if err else None


def soon(what, fn, seconds=20):
    end = time.time() + seconds
    got = fn()
    while not got and time.time() < end:
        time.sleep(0.02)
        got = fn()
    check(got, "%s: not within %d s" % (what, seconds))


def side_by_side(fns):
    ts = [threading.Thread(target=f) for f in fns]
    for t in ts:
        t.start()
    for t in ts:
        t.join()


# A module over a foreign server `NAME`: tasks that ask, and an actor whose `once` action pays.
MODULE = """create or replace module as $reeve$module m_NAME;
use service NAME;
pub task ask(k: text, a: text) {
    let r = "";
    try { r = NAME.balance(@{account: $a}) as text; }
    catch e { r = "${e.kind}: ${e.message}"; }
    sql insert into out values ($k, $r);
}
pub task raw(a: text) { NAME.balance(@{account: $a}); }
pub actor payer {
    pub event ask(what: text);
    event done(what: text);
    pub state said(what: text, how: text);
    on ask(what) { do pay(what); }
    on done(what) { sql insert into said values ($what, 'done'); }
    on pay.failed(what, why) { sql insert into said values ($what, 'failed: ' || $why); }
    on pay.unknown(what) { sql insert into said values ($what, 'unknown'); }
    do pay(what: text) once {
        let r = NAME.pay(@{account: $what, cents: 5});
        send self.done(what);
    }
}
$reeve$"""


def service(c, name, address, more="", interface="acme.Bank"):
    q(c, "create server %s foreign data wrapper hrpc options (interface '%s', address '%s'%s)" % (name, interface, address, more))


def bank(c, name, address, more=""):
    service(c, name, address, more)
    define(c, MODULE.replace("NAME", name))


_asked = itertools.count()


def value(c, call):
    """What a task says, that writes it to `out` with the key it is given first."""
    k = "k%d" % next(_asked)
    q(c, "call " + call.replace("(", "('%s', " % k, 1))
    return str(one(c, "select v from out where k = '%s'" % k))


def ask(c, name, what):
    return value(c, "m_%s.ask('%s')" % (name, what))


def number(c, name, what):
    r = ask(c, name, what)
    check(r is not None and r.isdigit(), "%s of %s: %s" % (what, name, r))
    return int(r) if r and r.isdigit() else -1


# ---- The parts

def transports():
    pki = os.path.join(WORK, "pki")
    all_ = Service("--pki", pki, ports=("port", "h2c", "h2", "h3", "quic"))
    known = Service("--pki", os.path.join(WORK, "pki2"), "--clients", ports=("h2", "h3", "quic"))
    keys = os.path.join(WORK, "keys")
    os.makedirs(keys)
    pki2 = os.path.join(WORK, "pki2")
    for f, to in ((pki + "/ca.pem", "lab.crt"), (pki2 + "/ca.pem", "lab2.crt"), (pki2 + "/a.pem", "shop.crt"), (pki2 + "/a.key", "shop.key"),
                  (pki2 + "/a.pem", "open.crt"), (pki2 + "/a.key", "open.key")):
        shutil.copy(f, os.path.join(keys, to))
    os.chmod(keys + "/shop.key", 0o600)
    os.chmod(keys + "/open.key", 0o644)
    s = Server("transports", "--service-keys", keys)
    c = connect(s)
    for scheme, key in (("tcp", "port"), ("h2c", "h2c"), ("h2", "h2"), ("h3", "h3"), ("quic", "quic")):
        secure = scheme in ("h2", "h3", "quic")
        for host, name in (("127.0.0.1", scheme), ("localhost", scheme + "n")):
            bank(c, name, "%s://%s:%d" % (scheme, host, all_.ports[key]), ", ca 'lab'" if secure else "")
            check(ask(c, name, "abc") == "30000000000", "over %s to %s: %s" % (scheme, host, ask(c, name, "abc")))
            check(ask(c, name, "none") == "service_error: %s.balance: no such account" % name, "an Err over %s: %s" % (scheme, ask(c, name, "none")))
        if secure:
            bank(c, scheme + "x", "%s://127.0.0.1:%d" % (scheme, all_.ports[key]))
            was = ask(c, scheme + "x", "abc")
            check(was.startswith("unavailable: ") and "certificate" in was.lower(), "%s without the service's authority: %s" % (scheme, was))
            bank(c, scheme + "_c", "%s://127.0.0.1:%d" % (scheme, known.ports[key]), ", ca 'lab2'")
            was = ask(c, scheme + "_c", "abc")
            check(was.startswith("unavailable: "), "%s without a certificate of ours: %s" % (scheme, was))
            q(c, "create user mapping for current_user server %s_c options (certificate 'shop')" % scheme)
            check(ask(c, scheme + "_c", "abc") == "30000000000", "%s with one: %s" % (scheme, ask(c, scheme + "_c", "abc")))
            for name, why in (("open", "open.key of --service-keys can be read by others"), ("nobody", "nobody.crt of --service-keys: No such file")):
                q(c, "alter user mapping for current_user server %s_c options (set certificate '%s')" % (scheme, name))
                was = ask(c, scheme + "_c", "abc")
                check(was.startswith("unavailable: ") and why in was, "%s, the certificate `%s`: %s" % (scheme, name, was))
    # A certificate where there can be none.
    bank(c, "plain", "tcp://127.0.0.1:%d" % all_.port, ", ca 'lab'")
    check("has no certificates" in ask(c, "plain", "abc"), "a certificate over TCP: %s" % ask(c, "plain", "abc"))
    # Not there at all.
    bank(c, "nobody", "tcp://127.0.0.1:%d" % free_port())
    check(ask(c, "nobody", "abc").startswith("unavailable: "), "nobody listens: %s" % ask(c, "nobody", "abc"))
    bank(c, "noname", "tcp://no-such-host.invalid:1")
    check("the name \"no-such-host.invalid\" is not known" in ask(c, "noname", "abc"), "no such name: %s" % ask(c, "noname", "abc"))
    bank(c, "six", "tcp://[::1]:1")
    check("IPv6" in ask(c, "six", "abc"), "IPv6: %s" % ask(c, "six", "abc"))
    service(c, "other", "tcp://127.0.0.1:%d" % all_.port, interface="acme.Shop")
    check("it has no interface \"acme.Shop\"" in (error(c, "select reeve_service('other', true)") or ("", ""))[1], "an interface it has not: %s" % (error(c, "select reeve_service('other', true)"),))
    # Two servers of one address have one session; every thread its own.
    check(number(c, "tcp", "!sessions") <= 12, "sessions: %d" % number(c, "tcp", "!sessions"))
    s.stop()
    # Without --service-keys.
    s = Server("transports")
    c = connect(s)
    check("--service-keys, which is not given" in ask(c, "h2", "abc"), "a certificate without --service-keys: %s" % ask(c, "h2", "abc"))
    s.stop()


def values():
    a = Service("--calls", "4")
    s = Server("values", "--service-idle", "1")
    c = connect(s)
    bank(c, "bank", "tcp://127.0.0.1:%d" % a.port, ", timeout '20 s'")
    service(c, "kinds", "tcp://127.0.0.1:%d" % a.port, interface="acme.Kinds")
    # What the caller tells of itself.
    was = ask(c, "bank", "!who")
    check(was.startswith("service_error: bank.balance:  ") and 15000 < int(was.split()[-1]) <= 20000, "a task tells its time: %s" % was)
    q(c, "set statement_timeout = '5s'")
    was = ask(c, "bank", "!who")
    check(3000 < int(was.split()[-1]) <= 5000, "the statement's time, if it is shorter: %s" % was)
    q(c, "reset statement_timeout")
    q(c, "create table seen (x text)")
    define(c, """create module as $reeve$module w; use service bank;
pub actor teller {
    pub event tell(); do ask() once { bank.pay(@{account: "!who/x", cents: 5}); }
    pub state said(x: text);
    on tell() { do ask(); }
    on ask.failed(why) { sql insert into said values ($why); }
}$reeve$""")
    t = one(c, "select w.teller_new()")
    q(c, "select w.teller_tell('%s')" % t)
    soon("an action has asked", lambda: one(c, "select count(*) from w.teller_said") == "1" or number(c, "bank", "!count:x") == 1)
    # Deep, and many bytes, both ways.
    define(c, """create module as $reeve$module k; use service kinds;
pub task deep(k: text, n: int) { let a = @[7]; for i in 0..n { a = @[$a]; } let r = kinds.echo(@{any: $a}); sql insert into out values ($k, ${r == a}); }
pub task wide(k: text, n: int) { let r = kinds.texts(@{s: ${value(sql select repeat('x', $n))}, own: "y", b: ${value(sql select ''::bytea)}}); sql insert into out values ($k, length($r)); }
$reeve$""")
    check(value(c, "k.deep(4000)") == "true", "4000 arrays in one another")
    check(value(c, "k.wide(20000000)") == "20000002", "20 MB there and back")
    was = error(c, "call k.deep('x', 100000)")
    check(was and was[0] != "XX000", "a document too deep is an error: %s" % (was,))
    check(ask(c, "bank", "abc") == "30000000000", "and the next call is as before")
    # Above what the service takes at once: each waits for its turn.
    got = []
    side_by_side([lambda i=i: got.append(ask(connect(s), "bank", "!sleep:%d" % (100 + i))) for i in range(24)])
    check(sorted(got) == sorted(str(100 + i) for i in range(24)), "24 calls of a service that takes 4: %s" % got)
    # The service closes in good order: that call is answered, and the next finds another session.
    check(ask(c, "bank", "!drain") == "1" and ask(c, "bank", "abc") == "30000000000", "after a drain")
    # What is seen of it.
    d = connect(s)
    t = threading.Thread(target=lambda: ask(d, "bank", "!sleep:700"))
    t.start()
    soon("a wait is in pg_stat_activity", lambda: q(c, "select wait_event_type, wait_event from pg_stat_activity where wait_event = 'bank'") == [["Extension", "bank"]], 1)
    t.join()
    # No call for a second: the session is closed, and made anew.
    before = number(c, "bank", "!sessions")
    time.sleep(2.6)
    check(number(c, "bank", "!sessions") > before, "a session that nobody uses is closed")
    # A stop while a call waits.
    e = connect(s)

    def waits():
        try:
            e.query("call m_bank.raw('!sleep:30000')")
        except (EOFError, OSError):
            pass

    t = threading.Thread(target=waits)
    t.start()
    time.sleep(0.3)
    s.stop(15)
    t.join()


class Breaks:
    """Between msqld and a service: the connection is cut when `after` bytes have gone in all."""

    def __init__(self, to):
        self.to = to
        self.after = None
        self.gone = 0
        self.lock = threading.Lock()
        self.l = socket.create_server(("127.0.0.1", 0))
        self.port = self.l.getsockname()[1]
        threading.Thread(target=self.accepts, daemon=True).start()

    def begin(self, after):
        with self.lock:
            self.after, self.gone = after, 0

    def accepts(self):
        while True:
            a, _ = self.l.accept()
            try:
                b = socket.create_connection(("127.0.0.1", self.to))
            except OSError:
                a.close()
                continue
            for x, y in ((a, b), (b, a)):
                x.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
                threading.Thread(target=self.moves, args=(x, y), daemon=True).start()

    def moves(self, x, y):
        try:
            while True:
                d = x.recv(65536)
                if not d:
                    break
                with self.lock:
                    cut = self.after is not None and self.gone + len(d) >= self.after
                    if cut:
                        d = d[:self.after - self.gone]
                    self.gone += len(d)
                if d:
                    y.sendall(d)
                if cut:
                    break
        except OSError:
            pass
        for z in (x, y):
            try:
                z.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass


# V2: after `failed` the service has done nothing; what it has done is `done` or `unknown`.
def breaks():
    a = Service()
    s = Server("breaks")
    c = connect(s)
    bank(c, "direct", "tcp://127.0.0.1:%d" % a.port)
    went = {}
    lock = threading.Lock()

    def runs(lane):
        p = Breaks(a.port)
        x = connect(s)
        name = "b%d" % lane
        bank(x, name, "tcp://127.0.0.1:%d" % p.port)
        actor = one(x, "select m_%s.payer_new()" % name)

        def outcome(what):
            q(x, "select m_%s.payer_ask('%s', '%s')" % (name, actor, what))
            soon("%s ends" % what, lambda: one(x, "select count(*) from m_%s.payer_said where what = '%s'" % (name, what)) == "1")
            how = one(x, "select how from m_%s.payer_said where what = '%s'" % (name, what))
            done = number(x, "direct", "!count:" + what)
            how = how.split(":")[0]
            check((how, done) in (("done", 1), ("failed", 0), ("unknown", 0), ("unknown", 1)), "%s: %s, and the service has done it %d times" % (what, how, done))
            with lock:
                went[(how, done)] = went.get((how, done), 0) + 1
            return how

        p.begin(None)
        check(outcome("whole%d" % lane) == "done", "nothing is cut")
        # First on a session that is there (the bytes of one call), then from its first byte on.
        for k in range(1 + lane * 16, 1400, 8 * 16):
            p.begin(k)
            outcome("l%dk%d" % (lane, k))
            p.begin(1)                       # the session that is left, if one is, ends
            ask(x, name, "abc")
            p.begin(k)
            outcome("l%dn%d" % (lane, k))
            p.begin(None)
            check(outcome("l%dw%d" % (lane, k)) == "done", "and then all is well")
        x.terminate()

    side_by_side([lambda i=i: runs(i) for i in range(8)])
    print(went)
    check(all(went.get(k) for k in (("done", 1), ("failed", 0), ("unknown", 1))), "all ends have been met: %s" % went)
    # What the service itself does with a call.
    actor = one(c, "select m_direct.payer_new()")

    def ends(what, how):
        q(c, "select m_direct.payer_ask('%s', '%s')" % (actor, what))
        soon("%s ends" % what, lambda: one(c, "select count(*) from m_direct.payer_said where what = '%s'" % what) == "1")
        was = one(c, "select how from m_direct.payer_said where what = '%s'" % what)
        check(was.startswith(how), "%s: %s" % (what, was))

    ends("!cut/a", "unknown")
    ends("!fail:out of ink/a", "failed: out of ink")
    ends("!nothing/a", "unknown")
    ends("!text/a", "unknown")
    s.stop()


# V3.
def waiting():
    a = Service("--calls", "1000")
    s = Server("waiting", "--actor-actions", "4", "--actor-waiting", "100")
    c = connect(s)
    bank(c, "bank", "tcp://127.0.0.1:%d" % a.port, ", timeout '100 s'")
    q(c, "create table n (x bigint); insert into n values (0)")
    define(c, """create module as $reeve$module w;
pub actor works {
    pub event go(); event again(); pub state did(n: bigint);
    on go() { sql insert into did values (0); do work(); }
    on again() { sql update did set n = n + 1; do work(); }
    do work() once { let x = value(sql select sum(g) from generate_series(1, 2000) g); send self.again(); }
}$reeve$""")
    for _ in range(8):
        q(c, "select w.works_go('%s')" % one(c, "select w.works_new()"))
    done = lambda: int(one(c, "select coalesce(sum(n), 0)::bigint from w.works_did"))
    soon("the workers work", lambda: done() > 50)

    def speed():
        b, t = done(), time.time()
        time.sleep(1.5)
        return (done() - b) / (time.time() - t)

    alone = speed()
    waiters = [one(c, "select m_bank.payer_new()") for _ in range(100)]
    for i, w in enumerate(waiters):
        q(c, "select m_bank.payer_ask('%s', '!sleep:90000/w%d')" % (w, i))
    soon("all hundred wait", lambda: number(c, "bank", "!sleeping") == 100)
    beside = speed()
    told["actions beside those that wait"] = "%.0f a second, %.0f alone" % (beside, alone)
    check(beside > alone / 3, "actions a second: %.0f alone, %.0f beside a hundred that wait" % (alone, beside))
    w = connect(s)
    t = time.time()
    for _ in range(50):
        q(w, "update n set x = x + 1")
    check(time.time() - t < 3, "50 writes beside them: %.2f s" % (time.time() - t))
    # More than --actor-waiting: these keep their places, and there are two others.
    more = [one(c, "select m_bank.payer_new()") for _ in range(2)]
    for i, w in enumerate(more):
        q(c, "select m_bank.payer_ask('%s', '!sleep:500/m%d')" % (w, i))
    answered = lambda n: one(c, "select count(*) from m_bank.payer_said where how = 'done'") == str(n)
    soon("two more are answered", lambda: answered(2))
    check(number(c, "bank", "!sleeping") == 100, "all this while the hundred wait")
    t = time.time()
    number(c, "bank", "!wake")
    soon("all are answered", lambda: answered(102), 60)
    told["actions beside those that wait"] += ", a hundred answers at once taken in %.1f s" % (time.time() - t)
    s.stop()


# V5: whatever a service answers, its caller gets an error in time, and those who call another one see nothing.
def bad():
    good = Service()
    s = Server("bad")
    c = connect(s)
    bank(c, "good", "tcp://127.0.0.1:%d" % good.port)
    over = threading.Event()
    slowest = [0.0, 0]

    def others():
        x = connect(s)
        while not over.is_set():
            t = time.time()
            r = ask(x, "good", "abc")
            check(r == "30000000000", "a call of another service: %s" % r)
            slowest[0] = max(slowest[0], time.time() - t)
            slowest[1] += 1
        x.terminate()

    ts = [threading.Thread(target=others) for _ in range(4)]
    for t in ts:
        t.start()

    def kind(name, args, want, what="abc", asked=0):
        a = Service(*args)
        x = connect(s)
        bank(x, name, "tcp://127.0.0.1:%d" % a.port, ", timeout '1500 ms'")
        t = time.time()
        r = ask(x, name, what)
        check(r is not None and r.startswith(want), "%s: %s, wanted %s" % (name, r, want))
        check(time.time() - t < 3, "%s took %.1f s" % (name, time.time() - t))
        a.kill()
        x.terminate()

    def answers():
        x = connect(s)
        a = Service()
        bank(x, "wrong", "tcp://127.0.0.1:%d" % a.port, ", timeout '1500 ms'")
        for what, want in (("!text", "bad_answer: "), ("!nothing", "bad_answer: "), ("!fat:3", "bad_answer: "), ("!fail:no more", "service_error: "),
                           ("!never", "no_answer: "), ("!sleep:60000", "no_answer: "), ("!cut", "no_answer: "), ("!fat:80", ""), ("abc", "30000000000")):
            t = time.time()
            r = ask(x, "wrong", what)
            if what == "abc" and r.startswith("no_answer: ") and "outside [" in r:
                # On a slow machine !fat:80 is given up before its answer is there: this call was sent beside it, and went with the connection.
                r = ask(x, "wrong", what)
            check(r is not None and r.startswith(want) and (r == want or not r.isdigit()), "%s: %s" % (what, r and r[:200]))
            check(time.time() - t < 6, "%s took %.1f s" % (what, time.time() - t))
        # No text for an error, and too much of it: what is of it is one, to a client too.
        r = ask(x, "wrong", "!garbage")
        check(r.startswith("service_error: bad \ufffd\ufffd( and \ufffd zero \u20ac \u00e9\ufffd") and len(r) < 2100, "garbage: %r" % r[:200])
        e = error(x, "call m_wrong.raw('!garbage')")
        check(e and e[1].startswith("bad \ufffd\ufffd( and \ufffd zero \u20ac"), "garbage, unseen by the program: %r" % (e,))
        check(ask(x, "wrong", "abc") == "30000000000", "and the next one is well")
        a.kill()
        # The first may go before the connection is known to have ended.
        first, then = ask(x, "wrong", "abc"), ask(x, "wrong", "abc")
        check(first.startswith(("unavailable: ", "no_answer: ")) and then.startswith("unavailable: "), "a service that was killed: %s; %s" % (first, then))
        x.terminate()

    def killed():
        a = Service()
        x = connect(s)
        bank(x, "killed", "tcp://127.0.0.1:%d" % a.port, ", timeout '20 s'")
        got = []
        t = threading.Thread(target=lambda: got.append((ask(x, "killed", "!sleep:15000"), time.time())))
        t.start()
        y = connect(s)
        soon("it works", lambda: number(y, "killed", "!sleeping") == 1)
        y.terminate()
        at = time.time()
        a.kill()
        t.join()
        check(got[0][0].startswith("no_answer: ") and got[0][1] - at < 1, "killed while it works: %s after %.2f s" % (got[0][0], got[0][1] - at))
        # Back on the same port: the next call reaches it.
        b = Service(port=a.port)
        check(ask(x, "killed", "abc") == "30000000000", "and back again: %s" % ask(x, "killed", "abc"))
        b.kill()
        x.terminate()

    # One that accepts, and says nothing, or something that is no HRPC.
    def silent(name, says, scheme="tcp"):
        if scheme in ("quic", "h3"):
            l = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
            l.bind(("127.0.0.1", 0))
        else:
            l = socket.create_server(("127.0.0.1", 0))
        kept = []

        def accepts():
            while True:
                try:
                    k, _ = l.accept()
                except OSError:
                    return
                kept.append(k)
                if says:
                    k.sendall(says)

        if l.type == socket.SOCK_STREAM:
            threading.Thread(target=accepts, daemon=True).start()
        x = connect(s)
        bank(x, name, scheme + "://127.0.0.1:%d" % l.getsockname()[1], ", timeout '1500 ms'")
        t = time.time()
        r = ask(x, name, "abc")
        check(r.startswith("unavailable: ") and time.time() - t < 3, "%s: %s in %.1f s" % (name, r, time.time() - t))
        l.close()
        x.terminate()

    side_by_side([
        answers, killed,
        lambda: kind("undescribed", ("--describe", "no"), "unavailable: "),
        lambda: kind("undigested", ("--describe", "undigested"), "30000000000"),
        lambda: kind("mute", ("--describe", "never"), "unavailable: "),
        lambda: kind("cuts", ("--describe", "cut"), "unavailable: "),
        lambda: kind("lies", ("--describe", "lies"), "30000000000"),
        lambda: kind("changes", ("--describe", "other"), "30000000000"),
        lambda: silent("silent", b""),
        lambda: silent("web", b"HTTP/1.1 400 Bad Request\r\nContent-Length: 0\r\n\r\n" * 20),
        lambda: silent("noise", bytes(range(256)) * 64),
        *[lambda k=k: silent("silent_" + k, b"", k) for k in ("h2c", "h2", "h3", "quic")],
        lambda: silent("noise_h2", bytes(range(256)) * 64, "h2"),
    ])
    over.set()
    for t in ts:
        t.join()
    check(slowest[1] > 100 and slowest[0] < 1.5, "calls of a good service beside the bad ones: %d, the slowest %.2f s" % (slowest[1], slowest[0]))
    s.stop()


# V7.
def cancels():
    a = Service()
    s = Server("cancels")
    c = connect(s)
    bank(c, "bank", "tcp://127.0.0.1:%d" % a.port)
    x = connect(s)
    pid = one(x, "select pg_backend_pid()")
    took = []
    for i in range(10):
        got = []
        t = threading.Thread(target=lambda: got.append((error(x, "call m_bank.raw('!sleep:20000')"), time.time())))
        t.start()
        soon("it waits", lambda: number(c, "bank", "!sleeping") == 1 and one(c, "select wait_event from pg_stat_activity where pid = %s" % pid) == "bank")
        at = time.time()
        q(c, "select pg_cancel_backend(%s)" % pid)
        t.join()
        check(got[0][0] and got[0][0][0] == "57014", "a cancel's error: %s" % (got[0][0],))
        took.append((got[0][1] - at) * 1000)
    took.sort()
    told["a cancel"] = "%.0f ms, the slowest %.0f" % (took[5], took[-1])
    check(took[5] < 50, "a cancel ends a wait in 50 ms: %s" % ", ".join("%.0f" % t for t in took))
    soon("and the service is told", lambda: number(c, "bank", "!cancels") == 10, 2)
    # The statement's own time.
    q(x, "set statement_timeout = '200ms'")
    t = time.time()
    was = error(x, "call m_bank.raw('!sleep:20000')")
    check(was and was[0] == "57014" and time.time() - t < 1, "statement_timeout: %s in %.2f s" % (was, time.time() - t))
    # An action: `within` ends it, and it is not known what it did.
    define(c, """create module as $reeve$module w; use service bank;
pub actor hurried {
    pub event go(); pub state said(how: text);
    on go() { do pay(); }
    on pay.failed(why) { sql insert into said values ('failed: ' || $why); }
    on pay.unknown() { sql insert into said values ('unknown'); }
    do pay() once within "300 milliseconds" { bank.pay(@{account: "!sleep:20000/h", cents: 5}); }
}$reeve$""")
    h = one(c, "select w.hurried_new()")
    q(c, "select w.hurried_go('%s')" % h)
    soon("`within` ends an action", lambda: q(c, "select how from w.hurried_said") == [["unknown"]], 5)
    soon("and the service is told", lambda: number(c, "bank", "!cancels") == 12, 2)
    # The client goes: nobody waits any more.
    y = connect(s)
    y.send(b"Q", b"call m_bank.raw('!sleep:20000')\0")
    soon("it is there", lambda: one(c, "select count(*) from pg_stat_activity where wait_event = 'bank'") == "1", 5)
    s.stop()


# ---- Streams (SV4)

# A module over `acme.Talk`: tasks that read and give streams, and an actor whose `once` actions do.
TALK = """create or replace module as $reeve$module t_NAME;
use service NAME;
fn told(e) { return "${e.kind}: ${e.message}"; }
fn items(n: int, size: int) { return sql select repeat('a', $size) as sku, g as qty, 1 as parts from generate_series(0, $n - 1) g; }
pub task tell(k: text, how: text, n: int) {
    let r = 0; let end = "";
    try {
        let s = NAME.tell(@{how: $how, n: $n});
        for i, p in s { if p.n != i { fail("order", "${p.n} is number ${i}"); } r = r + 1; }
        end = "= ${s.result().parts}";
    }
    catch e { end = told(e); }
    sql insert into out values ($k, ${"${r} ${end}"});
}
pub task whole(k: text, how: text, n: int) {
    let r = "";
    try { r = "${len(rows(NAME.tell(@{how: $how, n: $n})))}"; } catch e { r = told(e); }
    sql insert into out values ($k, $r);
}
pub task some(k: text, how: text, n: int, way: text) {
    let r = 0;
    let read = fn(s) { for p in s { r = r + 1; if r == n { return r; } } };
    let s = NAME.tell(@{how: $how, n: ${n + 1000}});
    if way == "return" { read(s); }
    else if way == "error" { try { for p in s { r = r + 1; if r == n { fail("x", "enough"); } } } catch e { } }
    else { for p in s { r = r + 1; if r == n { break; } } }
    if way == "end" { return; }
    sql insert into out values ($k, $r);
}
pub task pause(k: text, how: text, n: int, after: int, seconds: numeric) {
    let r = 0; let end = "";
    try { for p in NAME.tell(@{how: $how, n: $n}) { r = r + 1; if r == after { let slept = row(sql select pg_sleep($seconds)); } } }
    catch e { end = told(e); }
    sql insert into out values ($k, ${"${r}${end}"});
}
pub task add(k: text, how: text, n: int, size: int) {
    let r = "";
    try { r = "${NAME.add(@{how: $how, items: ${items(n, size)}})}"; } catch e { r = told(e); }
    sql insert into out values ($k, $r);
}
pub task each(k: text, n: int) {
    let sum = 0;
    for x in NAME.each(@{by: 3, xs: ${sql select g from generate_series(1, $n) g}}) { sum = sum + x; }
    sql insert into out values ($k, $sum);
}
pub task pairs(k: text, n: int) {
    let r = 0;
    for p in NAME.tell(@{how: "a", n: $n}) { for q in NAME.tell(@{how: "b", n: 3}) { r = r + q.n; } r = r + NAME.add(@{how: "", items: @[@{sku: "a", qty: 1}]}); }
    sql insert into out values ($k, $r);
}
pub task raw(how: text, n: int) { for p in NAME.tell(@{how: $how, n: $n}) { } }
pub actor reader {
    pub event ask(what: text, how: text, n: int);
    event done(what: text, n: int);
    pub state said(what: text, how: text);
    on ask(what, how, n) { if how == "add" { do give(what, n); } else { do read(what, how, n); } }
    on done(what, n) { sql insert into said values ($what, ${"done ${n}"}); }
    on read.failed(what, how, n, why) { sql insert into said values ($what, 'failed: ' || $why); }
    on read.unknown(what, how, n) { sql insert into said values ($what, 'unknown'); }
    on give.failed(what, n, why) { sql insert into said values ($what, 'failed: ' || $why); }
    on give.unknown(what, n) { sql insert into said values ($what, 'unknown'); }
    do read(what: text, how: text, n: int) once within "30 seconds" {
        let r = 0;
        for p in NAME.tell(@{how: $how, n: $n}) { r = r + 1; }
        send self.done(what, r);
    }
    do give(what: text, n: int) once {
        let r = NAME.add(@{how: ${"!${what}"}, items: ${items(n, 1)}});
        send self.done(what, r);
    }
}
$reeve$"""


def talk(c, name, address, more=""):
    service(c, name, address, more, "acme.Talk")
    define(c, TALK.replace("NAME", name))


def tell(c, name, how, n):
    return value(c, "t_%s.tell('%s', %d)" % (name, how, n))


def add(c, name, how, n, size=1):
    return value(c, "t_%s.add('%s', %d, %d)" % (name, how, n, size))


def outcome(c, name, actor, what, how, n, seconds=20):
    """How an action ended that read a stream or, with `how` "add", gave one."""
    q(c, "select t_%s.reader_ask('%s', '%s', '%s', %d)" % (name, actor, what, how, n))
    soon("%s ends" % what, lambda: one(c, "select count(*) from t_%s.reader_said where what = '%s'" % (name, what)) == "1", seconds)
    return str(one(c, "select how from t_%s.reader_said where what = '%s'" % (name, what)))


# Over every transport, both ways, more than a window of both at once.
def streams():
    pki = os.path.join(WORK, "pki_s")
    a = Service("--pki", pki, "--calls", "4", ports=("port", "h2c", "h2", "h3", "quic"))
    keys = os.path.join(WORK, "keys_s")
    os.makedirs(keys)
    shutil.copy(pki + "/ca.pem", keys + "/lab.crt")
    s = Server("streams", "--service-keys", keys)
    c = connect(s)
    bank(c, "bank", "tcp://127.0.0.1:%d" % a.port)

    def over(scheme):
        x = connect(s)
        talk(x, scheme, "%s://127.0.0.1:%d" % (scheme, a.ports["port" if scheme == "tcp" else scheme]), ", ca 'lab'" if scheme in ("h2", "h3", "quic") else "")
        for n in (0, 1, 3000):
            check(tell(x, scheme, "x", n) == "%d = %d" % (n, n), "%d messages over %s: %s" % (n, scheme, tell(x, scheme, "x", n)))
        was = tell(x, scheme, "poor", 5)
        check(was == "5 NoMoney: %s.tell: no more money" % scheme, "an Err after five over %s: %s" % (scheme, was))
        was = tell(x, scheme, "!fat:300", 20)
        check(was == "20 = 20", "messages larger than a window over %s: %s" % (scheme, was))
        for n in (0, 1, 20000):
            was = add(x, scheme, "!%s%d" % (scheme, n), n)
            check(was == str(n) and number(x, "bank", "!whole:%s%d" % (scheme, n)) == 1, "%d given over %s: %s" % (n, scheme, was))
        was = add(x, scheme, "!%s_fat" % scheme, 20, 300000)
        check(was == "20", "items larger than a window over %s: %s" % (scheme, was))
        check(add(x, scheme, "none", 5) == "service_error: %s.add: nothing is added" % scheme, "an Err to a stream over %s" % scheme)
        # It answers before it has taken all: the rest is not sent, and its answer counts.
        was = add(x, scheme, "!early:7/%s_e" % scheme, 5000, 1000)
        check(was == "7", "an answer before the end of what is given over %s: %s" % (scheme, was))
        was = value(x, "t_%s.each(20000)" % scheme)
        check(was == str(3 * 20000 * 20001 // 2), "both at once over %s: %s" % (scheme, was))
        check(value(x, "t_%s.pairs(10)" % scheme) == "40", "streams and calls in a loop over %s" % scheme)
        x.terminate()

    side_by_side([lambda k=k: over(k) for k in ("tcp", "h2c", "h2", "h3", "quic")])
    # More of them than the service takes at once: each waits for its turn.
    got = []
    side_by_side([lambda i=i: got.append(tell(connect(s), "tcp", "!slow:10", 10 + i)) for i in range(24)])
    check(sorted(got) == sorted("%d = %d" % (10 + i, 10 + i) for i in range(24)), "24 streams of a service that takes 4: %s" % got)
    s.stop()


# V8: the line breaks after any number of bytes. What is read is a beginning of what was sent, and all of it if there
# is no error; so for the service; and `failed` only when it has done nothing.
def torn():
    a = Service()
    s = Server("torn")
    c = connect(s)
    bank(c, "direct", "tcp://127.0.0.1:%d" % a.port)
    N, met, lock = 30, {}, threading.Lock()

    def runs(lane):
        p = Breaks(a.port)
        x = connect(s)
        name = "s%d" % lane
        talk(x, name, "tcp://127.0.0.1:%d" % p.port)
        actor = one(x, "select t_%s.reader_new()" % name)
        p.begin(None)
        check(tell(x, name, "x", N) == "%d = %d" % (N, N), "nothing is cut")

        def met_one(k):
            with lock:
                met[k] = met.get(k, 0) + 1

        for k in range(1 + lane * 32, 9000, 8 * 32):
            for fresh in (False, True):
                if fresh:                        # from the connection's first byte
                    p.begin(1)
                    tell(x, name, "x", 1)
                what = "l%dk%d%s" % (lane, k, "n" if fresh else "")
                p.begin(k)
                was = tell(x, name, "x", N)
                n, _, end = was.partition(" ")
                check((n == str(N) and end == "= %d" % N) or (int(n) <= N and end.startswith(("no_answer: ", "unavailable: "))), "%s: %s" % (what, was))
                met_one("read all" if end.startswith("=") else "read some" if 0 < int(n) < N else "read none" if n == "0" else "read all, no answer")
                p.begin(k)
                was = add(x, name, "!t" + what, N)
                taken, whole = number(x, "direct", "!taken:t" + what), number(x, "direct", "!whole:t" + what)
                check(was == str(N) or was.startswith(("no_answer: ", "unavailable: ")), "%s: %s" % (what, was))
                check(taken == N if whole or was == str(N) else taken <= N, "%s: %s, and the service has taken %d, whole: %d" % (what, was, taken, whole))
                check(taken == 0 or not was.startswith("unavailable: "), "%s: %s, and the service has taken %d" % (what, was, taken))
                met_one("given all" if whole else "given some" if taken else "given none")
                if k % 3 == lane % 3:
                    p.begin(k)
                    was = outcome(x, name, actor, "a" + what, "add", N)
                    taken, whole = number(x, "direct", "!taken:a" + what), number(x, "direct", "!whole:a" + what)
                    check(was == "done %d" % N and whole or was == "unknown" or was.startswith("failed: ") and not taken, "%s: %s, and the service has taken %d, whole: %d" % (what, was, taken, whole))
                    met_one("action " + was.split()[0].rstrip(":"))
            p.begin(None)
            check(tell(x, name, "x", 2) == "2 = 2", "and then all is well")
        x.terminate()

    side_by_side([lambda i=i: runs(i) for i in range(8)])
    print(sorted(met.items()))
    check(all(met.get(k) for k in ("read all", "read some", "read none", "given all", "given some", "given none", "action done", "action failed", "action unknown")),
          "all ends have been met: %s" % met)
    s.stop()


# Who reads slowly holds the service back; `timeout` counts from what has moved last.
def paces():
    a = Service("--calls", "1000")
    s = Server("paces", "--actor-actions", "2")
    c = connect(s)
    bank(c, "bank", "tcp://127.0.0.1:%d" % a.port)
    talk(c, "talk", "tcp://127.0.0.1:%d" % a.port, ", timeout '1 s'")

    def held():
        b = Service()
        x, y = connect(s), connect(s)
        bank(x, "bank2", "tcp://127.0.0.1:%d" % b.port)
        talk(x, "fat", "tcp://127.0.0.1:%d" % b.port, ", timeout '1 s'")
        got = []
        t = threading.Thread(target=lambda: got.append(value(x, "t_fat.pause('!fat:32', 400, 3, 1.5)")))
        t.start()
        soon("it has begun", lambda: number(y, "bank2", "!told") >= 3)
        time.sleep(0.7)
        n = number(y, "bank2", "!told")
        check(n <= 12, "the reader has 3 of 400 and sleeps, and %d have been sent" % n)
        t.join()
        check(got == ["400"], "and then it reads on: %s" % got)

    def longer(what, call, want, least, most):
        x = connect(s)
        t = time.time()
        was = value(x, call)
        t = time.time() - t
        check(was == want if isinstance(want, str) else was.startswith(want[0]), "%s: %s" % (what, was))
        check(least < t < most, "%s took %.1f s" % (what, t))
        x.terminate()

    def places():
        # Two actions run at once, and twenty wait for messages.
        x = connect(s)
        t = time.time()
        actors = [one(x, "select t_talk.reader_new()") for _ in range(20)]
        for i, w in enumerate(actors):
            q(x, "select t_talk.reader_ask('%s', 'p%d', '!slow:300', 5)" % (w, i))
        soon("all have read", lambda: one(x, "select count(*) from t_talk.reader_said where how = 'done 5'") == "20", 12)
        check(time.time() - t < 6, "twenty streams of 1.5 s, two places: %.1f s" % (time.time() - t))

    side_by_side([
        held, places,
        lambda: longer("a stream of 2.4 s", "t_talk.tell('!slow:300', 8)", "8 = 8", 2.3, 6),
        lambda: longer("a stream that stalls", "t_talk.tell('!stall:3', 8)", ["3 no_answer: "], 0.9, 3),
        lambda: longer("one that never begins", "t_talk.tell('!stall:0', 8)", ["0 no_answer: "], 0.9, 3),
        lambda: longer("what is given for 3 s", "t_talk.add('!slow:50/up', 60, 8000)", "60", 2.9, 7),
        lambda: longer("a program that sleeps longer than `timeout`", "t_talk.pause('!slow:100', 25, 1, 1.8)", "25", 1.7, 6),
        lambda: longer("and then waits for what comes no more", "t_talk.pause('!stall:2', 25, 2, 1.8)", ["2no_answer: "], 2.7, 5),
    ])
    s.stop()


# V5 and V7 with streams.
def ends():
    a = Service()
    s = Server("ends")
    c = connect(s)
    bank(c, "bank", "tcp://127.0.0.1:%d" % a.port)
    talk(c, "talk", "tcp://127.0.0.1:%d" % a.port, ", timeout '20 s'")
    for how, want in (("!bad:3", "3 bad_answer: "), ("!nothing:3", "3 bad_answer: "), ("!fail:3", "3 service_error: told so"), ("!fail:0", "0 service_error: told so")):
        was = tell(c, "talk", how, 5)
        check(was.startswith(want), "%s: %s" % (how, was))
    was = tell(c, "talk", "!cut:3", 5)
    check(int(was.split()[0]) <= 3 and was.split()[1] == "no_answer:", "!cut: %s" % was)
    check(tell(c, "talk", "x", 5) == "5 = 5", "and the next one is well")
    was = value(c, "t_talk.whole('!fat:1024', 100)")
    check(was.startswith("54000: ") and "64 MiB" in was, "rows() of 100 MiB: %s" % was)
    check(value(c, "t_talk.whole('!fat:1024', 40)") == "40", "rows() of 40 MiB")
    actor = one(c, "select t_talk.reader_new()")
    for what, how, want in (("a", "!fail:3", "failed: "), ("b", "!cut:3", "unknown"), ("c", "poor", "failed: "), ("d", "!bad:3", "unknown"), ("e", "x", "done 4")):
        was = outcome(c, "talk", actor, what, how, 4)
        check(was.startswith(want), "an action that reads %s: %s" % (how, was))
    # Who leaves tells the service.
    parted = lambda: number(c, "bank", "!parted")
    before = parted()
    for i, way in enumerate(("break", "return", "error", "end")):
        if way == "end":
            q(c, "call t_talk.some('no', '!endless:0', 5, 'end')")
        else:
            check(value(c, "t_talk.some('!endless:0', 5, '%s')" % way) == "5", "it leaves by " + way)
        soon("by %s: the service is told" % way, lambda: parted() == before + i + 1, 3)
    # A cancel, while it waits and while messages come.
    x = connect(s)
    pid = one(x, "select pg_backend_pid()")
    took = []
    for i in range(10):
        got, was = [], number(c, "bank", "!cancels") + parted()
        t = threading.Thread(target=lambda: got.append((error(x, "call t_talk.raw('%s', 5)" % ("!endless:0" if i % 2 else "!stall:2")), time.time())))
        told_before = number(c, "bank", "!told")
        t.start()
        soon("it reads", lambda: number(c, "bank", "!told") >= told_before + 2 and (i % 2 or number(c, "bank", "!sleeping") == 1))
        at = time.time()
        q(c, "select pg_cancel_backend(%s)" % pid)
        t.join()
        check(got[0][0] and got[0][0][0] == "57014", "a cancel's error: %s" % (got[0][0],))
        took.append((got[0][1] - at) * 1000)
        soon("the service is told of a cancel", lambda: number(c, "bank", "!cancels") + parted() == was + 1, 3)
    took.sort()
    told["a cancel of a stream"] = "%.0f ms, the slowest %.0f" % (took[5], took[-1])
    check(took[5] < 50, "a cancel ends a stream in 50 ms: %s" % ", ".join("%.0f" % t for t in took))
    q(x, "set statement_timeout = '300ms'")
    for how in ("!stall:2", "!endless:0"):
        t = time.time()
        was = error(x, "call t_talk.raw('%s', 5)" % how)
        check(was and was[0] == "57014" and time.time() - t < 1.5, "statement_timeout and %s: %s in %.2f s" % (how, was, time.time() - t))
    # An action's `within`; a client that goes; a stop.
    define(c, """create module as $reeve$module w; use service talk;
pub actor hurried {
    pub event go(); pub state said(how: text);
    on go() { do hear(); }
    on hear.failed(why) { sql insert into said values ('failed: ' || $why); }
    on hear.unknown() { sql insert into said values ('unknown'); }
    do hear() once within "300 milliseconds" { for p in talk.tell(@{how: "!endless:0", n: 1}) { } }
}$reeve$""")
    q(c, "select w.hurried_go('%s')" % one(c, "select w.hurried_new()"))
    soon("`within` ends a stream", lambda: q(c, "select how from w.hurried_said") == [["unknown"]], 5)
    before = parted()
    y = connect(s)
    y.send(b"Q", b"call t_talk.raw('!endless:0', 5)\0")
    soon("it is there", lambda: one(c, "select count(*) from pg_stat_activity where query like 'call t_talk.raw%'") >= "1", 5)
    time.sleep(0.2)
    check(parted() == before, "it reads")
    s.stop()


# V9.
STORE = """create module as $reeve$module o_NAME;
use service NAME;
pub task named(k: text, at: int, id: int) { let x = null; try { x = NAME.snapshot(@{at: $at}).users().find(@{id: $id}); } catch e { x = "${e.kind}: ${e.message}"; } sql insert into out values ($k, $x); }
pub task held(k: text, at: int, s: float) { let x = NAME.snapshot(@{at: $at}); let y = value(sql select 1 from pg_sleep($s)); let z = null;
    try { z = x.at(); } catch e { z = "${e.kind}: ${e.message}"; } sql insert into out values ($k, $z); }
pub task many(k: text, n: int, stop: int) { let sum = 0; for s in NAME.each(@{n: $n}) { sum = sum + s.at(); if sum >= stop { break; } } sql insert into out values ($k, $sum); }
pub task keeps(k: text, n: int) { let all = rows(NAME.each(@{n: $n})); sql insert into out values ($k, ${len(all)}); }
pub task fails(n: int) { let all = rows(NAME.each(@{n: $n})); fail("mine", "no"); }
pub actor user {
    pub event ask(at: int);
    event got(at: int, name: text);
    pub state said(at: int, how: text);
    on ask(at) { do find(at); }
    on got(at, name) { sql insert into said values ($at, $name); }
    on find.failed(at, why) { sql insert into said values ($at, 'failed: ' || $why); }
    do find(at: int) retry 2 { let s = NAME.snapshot(@{at: $at}); send self.got(at, s.users().find(@{id: 1})); }
}$reeve$"""


def objects():
    pki = os.path.join(WORK, "pki_objects")
    a = Service("--pki", pki, ports=("port", "h2c", "quic"))
    keys = os.path.join(WORK, "keys_objects")
    os.makedirs(keys)
    shutil.copy(pki + "/ca.pem", keys + "/lab.crt")
    s = Server("objects", "--service-keys", keys, "--service-idle", "1")
    c = connect(s)
    bank(c, "bank", "tcp://127.0.0.1:%d" % a.port)
    count = lambda what: number(c, "bank", what)
    held = lambda: count("!given") - count("!back") - count("!ended")
    for scheme, key in (("tcp", "port"), ("h2c", "h2c"), ("quic", "quic")):
        service(c, scheme, "%s://127.0.0.1:%d" % (scheme, a.ports[key]), ", ca 'lab'" if scheme == "quic" else "", interface="acme.Store")
        define(c, STORE.replace("NAME", scheme))
        before = count("!back")
        was = value(c, "o_%s.named(5, 1)" % scheme)
        check(was == "u1@5", "a chain over %s: %s" % (scheme, was))
        soon("both are given back over " + scheme, lambda: count("!back") == before + 2, 5)
        check(value(c, "o_%s.many(100, 100000)" % scheme) == "4950", "objects of a stream over " + scheme)
        check(value(c, "o_%s.keeps(3000)" % scheme) == "3000", "many at once over " + scheme)
        soon("all are given back over " + scheme, lambda: held() == 0, 10)
    check(count("!ended") == 0, "no session's end was needed for that: %s" % count("!ended"))
    # The session stays while somebody has an object of it, and no longer.
    was = value(c, "o_tcp.held(7, 3)")
    check(was == "7", "an object of a session that was idle: %s" % was)
    # Runs that end otherwise.
    was = error(c, "call o_tcp.fails(50)")
    check(was and was[0] == "P0001", "it fails: %s" % (was,))
    soon("what a run had that failed", lambda: held() == 0, 5)
    x = connect(s)
    pid = one(x, "select pg_backend_pid()")

    def cancelled(call, there):
        got = []
        t = threading.Thread(target=lambda: got.append(error(x, call)))
        t.start()
        soon("it waits: " + call, there, 10)
        q(c, "select pg_cancel_backend(%s)" % pid)
        t.join()
        check(got[0] and got[0][0] == "57014", "a cancel of %s: %s" % (call, got))
        soon("nothing stays of " + call, lambda: held() == 0, 10)
    cancelled("call o_tcp.held('x', 8, 20)", lambda: held() == 1)
    # Its answer has an object, and nobody waits for it any more: the session's end gives it back.
    before = count("!ended")
    cancelled("call o_tcp.named('x', 1000700, 1)", lambda: count("!sleeping") == 1)
    soon("the answer that nobody read", lambda: count("!ended") == before + 1, 10)
    check(value(c, "o_tcp.named(5, 1)") == "u1@5", "and the next one is well")
    check(int(value(c, "o_tcp.many(5000, 10)")) >= 10, "a loop that is left")
    soon("the rest of its objects", lambda: held() == 0, 10)
    # Each of these loops ends its session; its socket and its call go with it.
    files = lambda: len(os.listdir("/proc/%d/fd" % s.p.pid))
    was = files()
    for i in range(10):
        for scheme in ("tcp", "h2c", "quic"):
            value(c, "o_%s.many(5000, 10)" % scheme)
    soon("the sockets of loops that were left are closed: %d files before them" % was, lambda: files() <= was + 2, 10)
    # The session breaks under an object.
    # Two threads have a session each, and a connection is of one of them: two that have an object, and one call that breaks one's.
    y = connect(s)
    ts = [threading.Thread(target=lambda z=z, k=k: q(z, "call o_tcp.held('%s', 9, 2)" % k)) for z, k in ((x, "d1"), (y, "d2"))]
    for t in ts:
        t.start()
    soon("they have an object each", lambda: held() == 2, 10)
    for i in range(4):                             # connections go to the threads by turns
        q(connect(s), "call o_tcp.named('cut%d', 2000000, 1)" % i)
    for t in ts:
        t.join()
    was = [str(one(c, "select v from out where k = '%s'" % k)) for k in ("d1", "d2")]
    check(any(w.startswith("unavailable: ") for w in was) and all(w == "9" or w.startswith("unavailable: ") for w in was), "objects, and a session that broke: %s" % was)
    was = q(c, "select v from out where k like 'cut%'")
    check(len(was) == 4 and all(w[0].startswith("no_answer: ") for w in was), "the calls that broke them: %s" % was)
    soon("nothing stays", lambda: held() == 0, 10)
    # An action.
    user = one(c, "select o_tcp.user_new()")
    for i in range(20):
        q(c, "select o_tcp.user_ask('%s', %d)" % (user, i))
    soon("the actions have run", lambda: one(c, "select count(*) from o_tcp.user_said") == "20", 20)
    check(one(c, "select string_agg(how, ',' order by at) from o_tcp.user_said") == ",".join("u1@%d" % i for i in range(20)), "what they found: %s" % one(c, "select string_agg(how, ',' order by at) from o_tcp.user_said"))
    # Many at once.
    cs = [connect(s) for _ in range(8)]
    ks = ["p%d" % i for i in range(8)]

    def works(i):
        for n in range(10):
            q(cs[i], "delete from out where k = '%s'" % ks[i])
            q(cs[i], "call o_%s.keeps('%s', %d)" % (("tcp", "h2c", "quic")[i % 3], ks[i], 50 + n))
    side_by_side([lambda i=i: works(i) for i in range(8)])
    soon("nothing stays of them all", lambda: held() == 0, 10)
    check(count("!strange") == 0, "nothing was given back twice, nor called after that: %s" % count("!strange"))
    # A service that says nothing to who gives its objects back: its session is given up, and nothing else waits.
    m = Service("--mute")
    bank(c, "bank_mute", "tcp://127.0.0.1:%d" % m.port)
    service(c, "mute", "tcp://127.0.0.1:%d" % m.port, interface="acme.Store")
    define(c, STORE.replace("NAME", "mute"))
    t = time.time()
    check(value(c, "o_mute.named(5, 1)") == "u1@5" and value(c, "o_mute.keeps(300)") == "300", "a service that is mute")
    check(time.time() - t < 3, "nobody waits for it")
    was = number(c, "bank_mute", "!sessions")
    soon("another session", lambda: number(c, "bank_mute", "!sessions") > was, 20)
    check(value(c, "o_mute.named(6, 1)") == "u1@6", "and it can be called")
    s.stop()


ALL = {"transports": transports, "values": values, "breaks": breaks, "waiting": waiting, "bad": bad, "cancels": cancels,
       "streams": streams, "torn": torn, "paces": paces, "ends": ends, "objects": objects}


def main():
    def part(name):
        t = time.time()
        try:
            ALL[name]()
        except Exception:
            traceback.print_exc()
            check(False, "%s has not ended" % name)
        print("%s: %.1f s" % (name, time.time() - t), flush=True)

    side_by_side([lambda n=n: part(n) for n in (PARTS or ALL)])
    for p in started:
        if p.poll() is None:
            p.kill()
            p.wait()
    print("; ".join("%s: %s" % x for x in told.items()))
    print("ok" if not failures else "%d checks failed" % len(failures), flush=True)
    sys.stderr.flush()
    os._exit(1 if failures else 0)               # threads that wait for a connection do not hold it


main()
