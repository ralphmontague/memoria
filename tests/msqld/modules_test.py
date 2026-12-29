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

# Modules as services over HRPC (docs/reeve-services-design.md, "SV5 in detail"): an msqld whose modules another
# one calls, and a client in C++ that has their descriptions alone (client.cpp). V6 over the network; who calls,
# by name and by certificate, and what pg_hba.conf says of them; modules and databases that change under their
# callers; cancels, limits and places; stops, kills, and actors called by a `Ref` that outlived both servers.
# The parts run side by side, each with servers of its own.
#
#   modules_test.py MSQLD SERVICE CLIENT WORKDIR [PART ..]

import itertools
import json
import os
import signal
import socket
import subprocess
import sys
import threading
import time
import traceback

MSQLD, SERVICE, CLIENT, WORK, PARTS = sys.argv[1], sys.argv[2], sys.argv[3], sys.argv[4], sys.argv[5:]

_src = open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "services_test.py")).read()
_ns = {"__name__": "msqld_modules_common", "__file__": os.path.abspath(__file__)}
_argv = sys.argv
sys.argv = [_argv[0], MSQLD, SERVICE, WORK]
exec(compile(_src[:_src.rindex("\nmain()")], "services_test.py", "exec"), _ns)
sys.argv = _argv
for _n in ("Client", "Server", "check", "failures", "connect", "define", "error", "free_port", "one", "q", "side_by_side", "soon", "started"):
    globals()[_n] = _ns[_n]


class Caller:
    """msqld_test_client: a session of HRPC."""

    def __init__(self, address, user="-", *args):
        scheme, port = address.split("://")[0], address.rsplit(":", 1)[1]
        self.p = subprocess.Popen([CLIENT, scheme, port, user, *args], stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True, bufsize=1)
        started.append(self.p)
        self.opened = json.loads(self.p.stdout.readline())

    def tell(self, *words):
        self.p.stdin.write("\t".join(words) + "\n")
        self.p.stdin.flush()

    def hear(self):
        line = self.p.stdout.readline()
        return json.loads(line) if line else {"gone": "the client has ended"}

    def __call__(self, *words):
        if "gone" in self.opened:
            return self.opened
        self.tell(*words)
        return self.hear()

    def of(self, interface="postgres.shop"):
        r = self("describe", interface)
        check(r.get("digest"), "a description of %s: %s" % (interface, r))
        return self

    def call(self, fn, *args, interface="postgres.shop"):
        return self("call", interface, fn, *args)

    def end(self):
        self.p.stdin.close()
        self.p.wait()

    def kill(self):
        self.p.kill()
        self.p.wait()


def said(r):
    """What an answer comes to, in a few words."""
    for k in ("ok", "err", "failed", "gone"):
        if k in r:
            return "%s: %s" % (k, r[k])
    return "%s: %s" % (r.get("refused"), r.get("why"))


def module(c, text):
    define(c, "create or replace module as $reeve$%s$reeve$" % text)


def service(c, address, name="shop", interface="postgres.shop", user="postgres", more="", mapping=""):
    q(c, "create server %s foreign data wrapper hrpc options (interface '%s', address '%s'%s)" % (name, interface, address, more))
    q(c, "create user mapping for current_user server %s options (user '%s'%s)" % (name, user, mapping))


_asked = itertools.count()
Kept = "create table if not exists kept (k int primary key, v jsonb)"


def via(c, expr, name="shop"):
    """What an expression gives in a program of the calling server, as JSON; a string "kind: message" of an error."""
    k = next(_asked)
    _, err = c.query("do $reeve$ use service %s; let v = null; try { let x = %s; v = @{v: $x}; } catch e { v = @{e: \"${e.kind}: ${e.message}\"}; } "
                     "sql insert into kept values (%d, $v); $reeve$ language reeve" % (name, expr, k))
    if err:
        return "%s: %s" % (err.fields.get("C"), err.fields.get("M"))
    r = json.loads(one(c, "select v from kept where k = %d" % k))
    return r["e"] if "e" in r else r["v"]


def pair(name, *args, text=None):
    """Two servers: the modules of the first are the service `shop` of the second."""
    a = Server(name + "_a", "--hrpc-listen", "tcp://127.0.0.1:0", *args)
    b = Server(name + "_b")
    ca, cb = connect(a), connect(b)
    if text:
        module(ca, text)
    service(cb, a.modules[0])
    q(cb, Kept)
    return a, b, ca, cb


def calls_of(c, fn="%"):
    return int(one(c, "select count(*) from pg_stat_activity where application_name = 'hrpc' and state = 'active' and query like 'call of %s'" % fn))


# ---- The parts

Shop = """module shop;
pub schema Item { sku: text, qty: int, price: numeric }
pub schema Order { id: bigint, who: text, at: timestamptz, items: [Item], tags: any }
pub fn add(a: int, b: int) -> int { return a + b; }
pub fn turn(o: Order) -> Order { return @{id: ${o.id + 1}, who: "${o.who}!", at: ${o.at}, items: ${o.items}, tags: ${o.tags}}; }
pub fn items(n: int) -> [Item] { return sql select 'sku' || g as sku, g as qty, g * 0.25 as price from generate_series(1, $n) g order by g; }
pub fn put(n: int) -> int { sql insert into t values ($n); return n; }
pub fn bad(n: int) { sql insert into t values ($n); fail("Sold", "no ${n}", @{n: $n}); }
pub fn whoami() -> text { return value(sql select session_user || ' ' || current_user); }
pub task slow(ms: int) -> int { let x = value(sql select 1 from pg_sleep($ms / 1000.0)); sql insert into t values (-1); return 1; }
"""


def calls():
    a, b, ca, cb = pair("calls")
    q(ca, "create table t (n int)")
    module(ca, Shop)
    check(via(cb, "shop.add(@{a: 2, b: 3})") == 5, "a sum")
    o = """@{id: 7, who: "Ann", at: ${value(sql select '2026-12-28 10:00:00.123456+00'::timestamptz)}, items: @[@{sku: "a", qty: 1, price: ${value(sql select 12345678901234567890.05)}}], tags: @{x: @[1, null, true]}}"""
    was = via(cb, "shop.turn(@{o: %s})" % o)
    check(isinstance(was, dict) and was["id"] == 8 and was["who"] == "Ann!" and was["items"][0]["sku"] == "a" and was["tags"] == {"x": [1, None, True]}, "an order: %s" % (was,))
    exact = one(cb, "select v->'v'->'items'->0->>'price' from kept order by k desc limit 1")
    check(exact == "12345678901234567890.05", "a decimal is exact: %s" % exact)
    check(via(cb, "shop.bad(@{n: 1})") == "Sold: shop.bad: no 1", "an error: %s" % via(cb, "shop.bad(@{n: 1})"))
    check(one(ca, "select count(*) from t") == "0", "what failed has left nothing")
    check(via(cb, "shop.put(@{n: 3})") == 3 and one(ca, "select n from t") == "3", "what was done stays")
    check(via(cb, "shop.add(@{a: 2147483647, b: 1})").startswith("22003: "), "an error of SQL's: %s" % via(cb, "shop.add(@{a: 2147483647, b: 1})"))
    # Rows, more than a window of the stream has; a loop that leaves them; and none.
    for n in (0, 1, 20000):
        define(cb, "do $reeve$ use service shop; let n = 0; let s = 0; for i in shop.items(@{n: %d}) { n = n + 1; s = s + i.qty; } sql insert into out values ('r%d', $n || ' ' || $s); $reeve$ language reeve" % (n, n))
        check(one(cb, "select v from out where k = 'r%d'" % n) == "%d %d" % (n, n * (n + 1) // 2), "%d rows: %s" % (n, one(cb, "select v from out where k = 'r%d'" % n)))
    define(cb, "do $reeve$ use service shop; for i in shop.items(@{n: 20000}) { if i.qty == 3 { break; } } sql insert into out values ('left', 'ok'); $reeve$ language reeve")
    check(via(cb, "shop.add(@{a: 1, b: 1})") == 2, "after rows that nobody read")
    # A client that has the description alone.
    c = Caller(a.modules[0], "postgres").of()
    check(c("names").get("names") == ["postgres.shop"], "names: %s" % c("names"))
    check(c("describe", "postgres.none") == {"digest": None}, "of none: %s" % c("describe", "postgres.none"))
    c.of()
    check(said(c.call("add", "a=i:20", "b=i:22")) == "ok: 42", "by the client: %s" % c.call("add", "a=i:20", "b=i:22"))
    r = c.call("items", "n=i:3")
    check([json.loads(x)["qty"] for x in r.get("rows", [])] == [1, 2, 3], "rows by the client: %s" % r)
    r = c.call("bad", "n=i:5")
    check(r.get("err") == "postgres.shop.bad: no 5" and '"Sold"' in r["data"], "an error by the client: %s" % r)
    bad = c("raw", "postgres.shop")
    check("failed" in bad or "refused" in bad, "a command that is none: %s" % bad)
    check(said(c.call("add", "a=i:1", "b=i:1")) == "ok: 2", "and after it")
    no = Caller(a.modules[0], "postgres", "--no-rows").of()
    was = no.call("items", "n=i:3")
    check("ok" not in was and "stream" in json.dumps(was), "rows for whom has no stream: %s" % was)
    # Values in one another: some, too many for a program, and too many of a client that has no business here.
    module(ca, Shop + "pub fn any(a) { return @[$a, 5]; }")
    some = 100 if "/asan/" in MSQLD else 4000            # Writ's own walks are on the system's stack, and there its frames are larger
    for n, code in ((some, None), (4100, "54001"), (100000, "54001")):
        was = error(cb, "do $reeve$ use service shop; let a = null; for i in 0..%d { a = @[$a]; } shop.any(@{a: $a}); $reeve$ language reeve" % n)
        check(was is None if code is None else was and was[0] == code, "%d arrays in one another: %s" % (n, was))
    for to in ("postgres.shop", "logos.idl.Describe"):
        for n in (100, 900, 4000, 4096, 100000):
            r = Caller(a.modules[0], "postgres")("deep", to, str(n))
            check("failed" in r or "refused" in r or "gone" in r, "a command so deep: %s" % r)
    check(via(cb, "shop.add(@{a: 1, b: 1})") == 2, "both are there")
    # Each calls the other, and that one the first, in one place.
    module(cb, "module far; use service shop; pub task double(n: int) -> int { return shop.add(@{a: $n, b: $n}) as int; }")
    q(ca, "create server far foreign data wrapper hrpc options (interface 'postgres.far', address 'tcp://127.0.0.1:1')")
    b.stop()
    b = Server("calls_b", "--hrpc-listen", "tcp://127.0.0.1:0", "--hrpc-calls", "1")
    cb = connect(b)
    q(ca, "alter server far options (set address '%s')" % b.modules[0])
    q(ca, "create user mapping for current_user server far options (user 'postgres')")
    module(ca, Shop + "use service far; pub task there(n: int) -> int { return far.double(@{n: $n}) as int; }")
    check(via(cb, "shop.there(@{n: 21})") == 42, "there and back: %s" % via(cb, "shop.there(@{n: 21})"))
    # Many at once.
    got = []

    def many(i):
        x = connect(b)
        got.append([via(x, "shop.put(@{n: %d})" % (1000 + 100 * i + j)) for j in range(25)] == [1000 + 100 * i + j for j in range(25)])
        x.terminate()
    side_by_side([lambda i=i: many(i) for i in range(8)])
    check(got == [True] * 8, "many at once: %s" % got)
    check(one(ca, "select count(*) || ' ' || count(distinct n) from t where n >= 1000") == "200 200", "each once: %s" % one(ca, "select count(*) || ' ' || count(distinct n) from t where n >= 1000"))
    check(calls_of(ca) == 0, "none runs now")
    b.stop()
    a.stop()


def who():
    a = Server("who_a", "--hrpc-listen", "tcp://127.0.0.1:0", unknown=False)
    ca = connect(a)
    q(ca, "create table t (n int)")
    module(ca, Shop + "pub fn secret() -> int { return 1; }")
    module(ca, "module closed; pub fn x() -> int { return 1; }")
    q(ca, "create role robot login; create role ghost; create role locked login password 'x'; create role few login connection limit 1; "
          "grant usage on schema shop to public; revoke execute on function shop.secret() from public")
    at = a.modules[0]
    for user, why in (("-", "the call does not say who makes it"), ("nobody", 'role "nobody" does not exist'), ("ghost", 'role "ghost" is not permitted to log in'),
                      ("locked", 'a password is wanted of "locked"')):
        for r in (Caller(at, user)("describe", "postgres.shop"),):
            check(r.get("refused") == "DENIED" and why in r["why"], "%s: %s" % (user, r))
    names = Caller(at, "nobody")("names")
    check(names.get("names") == [], "of whom nobody knows: %s" % names)
    robot = Caller(at, "robot").of()
    check(robot("names").get("names") == ["postgres.shop"], "what robot may use: %s" % robot("names"))
    check("secret" not in robot("describe", "postgres.shop")["methods"], "what robot may not call is not told")
    check(robot("describe", "postgres.closed").get("refused") == "DENIED", "a closed schema: %s" % robot("describe", "postgres.closed"))
    robot.of()
    check(said(robot.call("whoami")) == "ok: robot postgres" or said(robot.call("whoami")) == "ok: robot robot", "who it is: %s" % robot.call("whoami"))
    # Two callers over one msqld's server, by their user mappings.
    b = Server("who_b", unknown=False)
    cb = connect(b)
    q(cb, Kept)
    service(cb, at, user="robot")
    check(str(via(cb, "shop.whoami(@{})")).startswith("robot "), "by a mapping: %s" % via(cb, "shop.whoami(@{})"))
    q(cb, "alter user mapping for current_user server shop options (set user 'postgres')")
    check(str(via(cb, "shop.whoami(@{})")).startswith("postgres "), "by another: %s" % via(cb, "shop.whoami(@{})"))
    q(cb, "alter user mapping for current_user server shop options (set user 'ghost')")
    was = str(via(cb, "shop.whoami(@{})"))
    check(was.startswith("unavailable: ") and "is not permitted to log in" in was, "one who may not: %s" % was)
    q(cb, "alter user mapping for current_user server shop options (drop user)")
    was = str(via(cb, "shop.whoami(@{})"))
    check(was.startswith("unavailable: ") and "user mapping" in was, "one without a name: %s" % was)
    # Places in CONNECTION LIMITs are held till the session ends.
    few = Caller(at, "few").of()
    r = Caller(at, "few")("describe", "postgres.shop")
    check(r.get("refused") == "DENIED" and "too many connections for role" in r["why"], "one too many: %s" % r)
    few.end()
    soon("its place is free", lambda: "digest" in Caller(at, "few")("describe", "postgres.shop"), 5)
    # What changes after the login is asked at each call.
    q(ca, "alter role robot nologin")
    r = robot.call("add", "a=i:1", "b=i:1")
    check(r.get("refused") == "DENIED", "no login any more: %s" % r)
    q(ca, "alter role robot login; revoke connect on database postgres from public")
    r = robot.call("add", "a=i:1", "b=i:1")
    check(r.get("refused") == "DENIED" and "permission denied for database" in r["why"], "no CONNECT: %s" % r)
    q(ca, "grant connect on database postgres to public; revoke usage on schema shop from public")
    r = robot.call("add", "a=i:1", "b=i:1")
    check("ok" not in r and "permission denied for schema shop" in json.dumps(r) or r.get("refused") == "CHANGED", "no USAGE: %s" % r)
    q(ca, "grant usage on schema shop to public")
    check(said(robot.call("add", "a=i:1", "b=i:1")) == "ok: 2", "again: %s" % robot.call("add", "a=i:1", "b=i:1"))
    # What one call sets is not there for the next one of the pool.
    module(ca, Shop + """pub task sets() { sql set work_mem = '77MB'; sql create temp table mine (n int); sql select set_config('my.own', 'x', false); }
pub fn has() { return value(sql select current_setting('work_mem') || ' ' || coalesce(current_setting('my.own', true), '') || ' ' || (to_regclass('mine') is null)); }""".replace("sql select set_config('my.own', 'x', false);", "let x = value(sql select set_config('my.own', 'x', false));"))
    robot.of()
    was = robot.call("has")
    robot.call("sets")
    check(robot.call("has") == was and "77MB" not in said(was), "a session is as new: %s, %s" % (was, robot.call("has")))
    a.stop()
    # pg_hba.conf.
    hba = os.path.join(WORK, "hba.conf")
    with open(hba, "w") as f:
        f.write("host all postgres 127.0.0.1/32 trust\nhost all robot 127.0.0.1/32 trust\nhost all few 127.0.0.1/32 reject\nhost all locked 127.0.0.1/32 scram-sha-256\n")
    a = Server("who_a", "--hrpc-listen", "tcp://127.0.0.1:0", "--hba", hba, unknown=False)
    at = a.modules[0]
    check("digest" in Caller(at, "robot")("describe", "postgres.shop"), "trust: %s" % Caller(at, "robot")("describe", "postgres.shop"))
    for user, why in (("few", "pg_hba.conf rejects connection"), ("locked", "HRPC takes none"), ("ghost", "no pg_hba.conf entry")):
        r = Caller(at, user)("describe", "postgres.shop")
        check(r.get("refused") == "DENIED" and why in r["why"], "%s by pg_hba.conf: %s" % (user, r))
    a.stop()
    b.stop()


def openssl(*args):
    subprocess.run(["openssl", *args], check=True, capture_output=True)


def pki(at, ca, *names):
    os.makedirs(at, exist_ok=True)
    f = lambda n: os.path.join(at, n)
    key = ["-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:prime256v1", "-nodes"]
    openssl("req", "-x509", *key, "-subj", "/CN=" + ca, "-days", "2", "-keyout", f(ca + ".key"), "-out", f(ca + ".crt"))
    for n in names:
        openssl("req", *key, "-subj", "/CN=" + n, "-keyout", f(n + ".key"), "-out", f(n + ".csr"))
        with open(f(n + ".ext"), "w") as e:
            e.write("subjectAltName=DNS:localhost,IP:127.0.0.1\n" if n == "server" else "extendedKeyUsage=clientAuth\n")
        openssl("x509", "-req", "-in", f(n + ".csr"), "-CA", f(ca + ".crt"), "-CAkey", f(ca + ".key"), "-CAcreateserial", "-days", "2", "-extfile", f(n + ".ext"), "-out", f(n + ".crt"))
        os.chmod(f(n + ".key"), 0o600)


def certificates():
    keys = os.path.join(WORK, "keys")
    pki(keys, "lab", "server", "robot", "locked")
    pki(os.path.join(WORK, "keys2"), "other", "robot")
    f = lambda n: os.path.join(keys, n)
    tls = ("--tls-cert", f("server.crt"), "--tls-key", f("server.key"))
    hba = os.path.join(WORK, "hba_cert.conf")
    with open(hba, "w") as x:
        x.write("host all postgres 127.0.0.1/32 trust\nhostssl all all 127.0.0.1/32 cert\n")
    a = Server("cert_a", *tls, "--tls-ca", f("lab.crt"), "--hba", hba, "--hrpc-listen", "quic://localhost:0", "--hrpc-listen", "tcp://127.0.0.1:0", unknown=False)
    ca = connect(a)
    q(ca, "create table t (n int); create role robot login; create role locked login password 'x'; create role stranger login")
    module(ca, Shop)
    q(ca, "grant usage on schema shop to public")
    quic = [m for m in a.modules if m.startswith("quic")][0]
    tcp = [m for m in a.modules if m.startswith("tcp")][0]
    mine = lambda n, d=keys: ("--ca", f("lab.crt"), "--certificate", os.path.join(d, n + ".crt"), os.path.join(d, n + ".key"))
    for name in ("robot", "locked"):
        for says in ("-", name):
            c = Caller(quic, says, *mine(name)).of()
            check(said(c.call("whoami")).startswith("ok: %s " % name), "%s by its certificate, saying %s: %s" % (name, says, c.call("whoami")))
    r = Caller(quic, "postgres", *mine("robot"))("describe", "postgres.shop")
    check(r.get("refused") == "DENIED" and 'the certificate is of "robot"' in r["why"], "a name that is not the certificate's: %s" % r)
    for what, c in (("none", Caller(quic, "robot", "--ca", f("lab.crt"))), ("another authority's", Caller(quic, "robot", *mine("robot", os.path.join(WORK, "keys2"))))):
        r = c("describe", "postgres.shop")
        check("gone" in r, "a certificate, %s: %s" % (what, r))
    r = Caller(tcp, "robot")("describe", "postgres.shop")
    check(r.get("refused") == "DENIED" and "no pg_hba.conf entry" in r["why"] and "no encryption" in r["why"], "without TLS: %s" % r)
    # PostgreSQL's port asks nobody for one.
    for tls_, code in ((True, "certificate"), (False, "no pg_hba.conf entry")):
        try:
            Client(a.port, user="robot", tls=tls_, params={"database": "postgres"})
            check(False, "robot is in without a certificate")
        except Exception as e:
            check(code in str(e), "robot at PostgreSQL's port, TLS %s: %s" % (tls_, e))
    # msqld as the caller.
    b = Server("cert_b", "--service-keys", keys)
    cb = connect(b)
    q(cb, Kept)
    q(cb, "create server shop foreign data wrapper hrpc options (interface 'postgres.shop', address '%s', ca 'lab')" % quic.replace("127.0.0.1", "localhost"))
    q(cb, "create user mapping for current_user server shop options (certificate 'robot')")
    check(str(via(cb, "shop.whoami(@{})")).startswith("robot "), "msqld's certificate: %s" % via(cb, "shop.whoami(@{})"))
    q(cb, "alter user mapping for current_user server shop options (add user 'postgres')")
    was = str(via(cb, "shop.whoami(@{})"))
    check(was.startswith("unavailable: ") and 'the certificate is of "robot"' in was, "a mapping with two names: %s" % was)
    a.stop()
    # Without a file a checked certificate is enough, for one with a password too.
    a = Server("cert_a", *tls, "--tls-ca", f("lab.crt"), "--hrpc-listen", "quic://127.0.0.1:0", unknown=False)
    c = Caller(a.modules[0], "-", *mine("locked")).of()
    check(said(c.call("whoami")).startswith("ok: locked "), "without a file: %s" % c.call("whoami"))
    a.stop()
    b.stop()
    # As many sessions as --max-connections, and a server of one database in a file.
    p = subprocess.Popen([MSQLD, "--listen", "127.0.0.1:0", "--db", os.path.join(WORK, "single.mdb"), "--hrpc-listen", "tcp://127.0.0.1:0", "--max-connections", "3"], stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)
    started.append(p)
    at = p.stdout.readline().split()[-1]
    c1 = Client(int(p.stdout.readline().split("127.0.0.1:")[1].split(",")[0]), user="postgres", params={"database": "any"})
    module(c1, "module shop; pub fn add(a: int, b: int) -> int { return a + b; }")
    first = Caller(at, "postgres")
    name = first("names").get("names")
    check(name and name[0].endswith(".shop"), "the interfaces of a file: %s" % name)
    first.end()
    time.sleep(0.3)
    cs = [Caller(at, "postgres") for _ in range(3)]
    check(all("names" in c("names") for c in cs), "a login holds a place")
    soon("three are in", lambda: said(cs[0].of(name[0]).call("add", "a=i:1", "b=i:2", interface=name[0])) == "ok: 3", 5)
    r = Caller(at, "postgres")("names")
    check("gone" in r, "one more than there may be: %s" % r)
    cs[1].end()
    soon("there is room again", lambda: "names" in Caller(at, "postgres")("names"), 5)
    p.send_signal(signal.SIGTERM)
    check(p.wait(20) == 0, "it ends")
    # What a command line may not say.
    for args, why in ((("--hrpc-listen", "quic://127.0.0.1:0"), "needs --tls-cert"), (("--tls-ca", f("lab.crt")), "needs --tls-cert"), (("--hrpc-listen", "h2://127.0.0.1:0"), "tcp://HOST:PORT"),
                      (("--hrpc-listen", "tcp://0.0.0.0:0"), "a non-loopback address needs"), (("--hrpc-listen", "tcp://127.0.0.1"), "no port"), (("--hrpc-listen", "tcp://127.0.0.1:70000"), "65535"),
                      (("--hba", hba), "does not check client certificates"), (("--hrpc-calls", "0"), "1 to 10000")):
        p = subprocess.run([MSQLD, "--listen", "127.0.0.1:0", "--data", os.path.join(WORK, "cert_no"), *args], capture_output=True, text=True, timeout=30)
        check(p.returncode != 0 and why in p.stderr, "%s: %s %s" % (args, p.returncode, p.stderr))


def changes():
    a, b, ca, cb = pair("changes")
    q(ca, "create table t (n int)")
    module(ca, Shop)
    ask = lambda: via(cb, "shop.add(@{a: 1, b: 2})")
    check(ask() == 3, "at first")
    # Told of a change by CHANGED: the call is made again by the new description, and is done once.
    module(ca, Shop.replace("pub fn put(n: int)", "pub fn put(n: int, why: text?)"))
    check(via(cb, "shop.put(@{n: 1})") == 1 and one(ca, "select count(*) from t") == "1", "a changed module, once")
    module(ca, Shop)
    define(cb, "do $reeve$ use service shop; let n = 0; for i in shop.items(@{n: 5}) { n = n + 1; } sql insert into out values ('again', $n::text); $reeve$ language reeve")
    check(one(cb, "select v from out where k = 'again'") == "5", "a changed module that sends rows")
    module(ca, Shop.replace("pub fn add(a: int, b: int) -> int { return a + b; }", "pub fn add(a: int, c: int) -> int { return a + c; }"))
    was = str(ask())
    check(was.startswith("42703: ") and "c: missing" in was, "a parameter that has gone: %s" % was)
    module(ca, Shop)
    check(ask() == 3, "and is there again: %s" % ask())
    # A client that does not know better is told, and nothing is done.
    r = Caller(a.modules[0], "postgres", "--other-digest").of().call("put", "n=i:9")
    check(r.get("refused") == "CHANGED" and one(ca, "select count(*) from t where n = 9") == "0", "another digest: %s" % r)
    # It changes all the time: a call is done once, or is refused and not done.
    q(ca, "delete from t")
    # A call that finds another module asks what it is, and is made again: how long that takes here.
    module(ca, Shop + "pub fn less() { }")
    began = time.time()
    ask()
    pause = max(0.02, 4 * (time.time() - began))
    going = [True]
    good, bad = [], []

    def turns():
        x = connect(a)
        for i in itertools.count():
            if not going[0]:
                break
            module(x, Shop + "pub fn more%d() { }" % (i % 7))
            time.sleep(pause)
        x.terminate()

    def puts(k):
        x = connect(b)
        for i in range(60):
            n = 100 * k + i
            r = via(x, "shop.put(@{n: %d})" % n)
            (good if r == n else bad).append((n, r))
        x.terminate()
    t = threading.Thread(target=turns)
    t.start()
    side_by_side([lambda k=k: puts(k) for k in range(3)])
    going[0] = False
    t.join()
    there = sorted(int(x[0]) for x in q(ca, "select n from t"))
    check(there == sorted(n for n, _ in good), "done: %d, said to be done: %d" % (len(there), len(good)))
    check(all(str(r).startswith("unavailable: ") for _, r in bad), "refused in other words: %s" % [r for _, r in bad if not str(r).startswith("unavailable: ")][:2])
    check(len(good) >= 150, "only %d of 180 were done; %s" % (len(good), bad[:1]))
    q(ca, "drop schema shop cascade")
    was = str(ask())
    check(was.startswith("unavailable: ") and "postgres.shop" in was, "a module that has gone: %s" % was)
    # Databases come, get another name, and go.
    q(ca, "create database two")
    two = Client(a.port, user="postgres", params={"database": "two"})
    q(two, "create table t (n int)")
    module(two, Shop)
    two.terminate()
    service(cb, a.modules[0], name="two", interface="two.shop")
    check(via(cb, "two.add(@{a: 1, b: 2})", "two") == 3, "of a new database: %s" % via(cb, "two.add(@{a: 1, b: 2})", "two"))
    q(ca, "alter database two rename to three")
    was = str(via(cb, "two.add(@{a: 1, b: 2})", "two"))
    check(was.startswith("unavailable: "), "its old name: %s" % was)
    service(cb, a.modules[0], name="three", interface="three.shop")
    check(via(cb, "three.add(@{a: 1, b: 2})", "three") == 3, "its new one: %s" % via(cb, "three.add(@{a: 1, b: 2})", "three"))
    c = Caller(a.modules[0], "postgres").of("three.shop")
    c.tell("call", "three.shop", "slow", "ms=i:20000")
    soon("it runs", lambda: calls_of(ca, "shop.slow") == 1, 5)
    was = error(ca, "drop database three")
    check(was and was[0] == "55006", "a database that a call uses: %s" % (was,))
    q(ca, "drop database three with (force)")
    r = c.hear()
    check("ok" not in r, "a call of a database that was dropped: %s" % r)
    check(c("describe", "three.shop") == {"digest": None}, "of a database that has gone: %s" % c("describe", "three.shop"))
    a.stop()
    b.stop()


def cancels():
    a, b, ca, cb = pair("cancels")
    q(ca, "create table t (n int)")
    module(ca, Shop)
    running = lambda: calls_of(ca, "shop.slow") >= 1
    ended = lambda: calls_of(ca) == 0

    def in_thread(sql):
        got = []
        x = connect(b)
        pid = one(x, "select pg_backend_pid()")
        t = threading.Thread(target=lambda: got.append(error(x, sql)))
        t.start()
        return pid, t, got
    slow = "do $reeve$ use service shop; shop.slow(@{ms: 20000}); $reeve$ language reeve"
    # By the caller's user, by its time.
    pid, t, got = in_thread(slow)
    soon("it runs", running)
    q(cb, "select pg_cancel_backend(%s)" % pid)
    t.join()
    check(got[0] == ("57014", "canceling statement due to user request"), "a cancel: %s" % (got,))
    soon("it was cancelled there too", ended, 2)
    q(cb, "set statement_timeout = 300")
    was = error(cb, slow)
    q(cb, "set statement_timeout = 0")
    check(was == ("57014", "canceling statement due to statement timeout"), "its time: %s" % (was,))
    soon("it was over there too", ended, 2)
    # By the other side: an error as any other, and the next call has a session.
    for fn in ("pg_cancel_backend", "pg_terminate_backend"):
        pid, t, got = in_thread(slow)
        soon("it runs", running)
        q(ca, "select %s(pid) from pg_stat_activity where query like 'call of%%'" % fn)
        t.join()
        check(got[0] and "canceling statement" in got[0][1], "%s of the call: %s" % (fn, got))
        check(via(cb, "shop.add(@{a: 1, b: 2})") == 3, "and after it")
    # By the client: its cancel, its limit, its end.
    c = Caller(a.modules[0], "postgres").of()
    c("start", "postgres.shop", "slow", "ms=i:20000")
    soon("it runs", running)
    began = time.time()
    r = c("cancel")
    check("ok" not in r and time.time() - began < 2, "cancelled: %s" % r)
    soon("it has ended", ended, 2)
    check(said(c.call("add", "a=i:1", "b=i:1")) == "ok: 2", "and after it: %s" % c.call("add", "a=i:1", "b=i:1"))
    began = time.time()
    r = Caller(a.modules[0], "postgres", "--timeout", "300").of().call("slow", "ms=i:20000")
    check("ok" not in r and time.time() - began < 3, "a limit that the caller does not watch: %s, %.1f s" % (r, time.time() - began))
    for i in range(5):
        c = Caller(a.modules[0], "postgres").of()
        c("start", "postgres.shop", "slow", "ms=i:20000")
        if i:
            time.sleep(0.01 * i)
        else:
            soon("it runs", running)
        c.kill()
    soon("its caller has gone", ended, 5)
    check(one(ca, "select count(*) from t") == "0", "none of them was done")
    a.stop()
    b.stop()


def places():
    a, b, ca, cb = pair("places", "--hrpc-calls", "2")
    q(ca, "create table t (n int)")
    module(ca, Shop)
    at = a.modules[0]
    cs = [Caller(at, "postgres").of() for _ in range(6)]
    for c in cs[:5]:
        c("start", "postgres.shop", "slow", "ms=i:1000")
    soon("two run", lambda: calls_of(ca, "shop.slow") == 2, 5)
    began = time.time()
    seen = set()
    done = [False]

    def look():
        x = connect(a)
        while not done[0]:
            seen.add(calls_of(x, "shop.slow"))
        x.terminate()
    t = threading.Thread(target=look)
    t.start()
    check([said(c("wait")) for c in cs[:5]] == ["ok: 1"] * 5, "all are done")
    done[0] = True
    t.join()
    check(max(seen) == 2, "at once: %s" % seen)
    check(1.5 < time.time() - began < 8, "five of a second in two places: %.1f s" % (time.time() - began))
    # One that waits for a place can leave.
    for c in cs[:2]:
        c("start", "postgres.shop", "slow", "ms=i:3000")
    soon("two run", lambda: calls_of(ca, "shop.slow") == 2, 5)
    cs[2]("start", "postgres.shop", "slow", "ms=i:3000")
    began = time.time()
    r = cs[2]("cancel")
    check("ok" not in r and time.time() - began < 1, "left the queue: %s, %.1f s" % (r, time.time() - began))
    for c in cs[:2]:
        c("cancel")
    # Those that wait for a service are not in the way of others.
    s = Service_()
    q(ca, "create server bank foreign data wrapper hrpc options (interface 'acme.Bank', address 'tcp://127.0.0.1:%d')" % s.port)
    module(ca, Shop + 'use service bank; pub task far(ms: int) { bank.balance(@{account: "!sleep:${ms}"}); }')
    for c in cs:
        c.of()
    for c in cs[:5]:
        c("start", "postgres.shop", "far", "ms=i:3000")
    soon("five wait", lambda: calls_of(ca, "shop.far") == 5, 5)
    began = time.time()
    check(said(cs[5].call("add", "a=i:1", "b=i:1")) == "ok: 2" and time.time() - began < 1, "others go on: %.1f s" % (time.time() - began))
    check(all("ok" in c("wait") for c in cs[:5]), "and they are answered")
    a.stop()
    b.stop()


Service_ = _ns["Service"]

Clerks = """module shop;
pub actor clerk {
    pub event add(n: int);
    pub state total(n: int);
    on new(n: int) { sql insert into total values ($n); }
    on add(n) { sql update total set n = total.n + $n; reply(value(sql select n from total)); }
    pub fn sum(times: int) -> int { return value(sql select n * $times from total); }
}
pub actor other { pub event add(n: int); pub fn sum(times: int) -> int { return 0; } }
pub task half(ms: int) { transaction { sql insert into t values (1); } let x = value(sql select 1 from pg_sleep($ms / 1000.0)); }
pub task slow(ms: int) { let x = value(sql select 1 from pg_sleep($ms / 1000.0)); }
pub fn add(a: int, b: int) -> int { return a + b; }
pub schema Row { t: text }
pub fn rows_of(n: int) -> [Row] { return sql select repeat('x', 1000) as t from generate_series(1, $n); }
"""

Payer = """module pay;
use service shop;
pub actor payer {
    pub event ask(ms: int);
    event done();
    pub state said(how: text);
    on ask(ms) { do pay(ms); }
    on done() { sql insert into said values ('done'); }
    on pay.failed(ms, why) { sql insert into said values ('failed: ' || $why); }
    on pay.unknown(ms) { sql insert into said values ('unknown'); }
    do pay(ms: int) once { shop.half(@{ms: $ms}); send self.done(); }
}
"""


def ends():
    port = free_port()
    listen = ("--hrpc-listen", "tcp://127.0.0.1:%d" % port)
    at = "tcp://127.0.0.1:%d" % port
    a, b = Server("ends_a", *listen), Server("ends_b")
    ca, cb = connect(a), connect(b)
    q(ca, "create table t (n int)")
    module(ca, Clerks)
    service(cb, at)
    q(cb, Kept)
    module(cb, Payer)
    # An actor by its reference.
    c = Caller(at, "postgres").of()
    ref = c.call("clerk_new", "n=i:10").get("ref")
    check(ref and len(ref) == 64, "a Ref: %s" % ref)
    check(said(c("at", ref, "shop.clerk", "add", "n=i:5")) == "ok: 15", "an event: %s" % c("at", ref, "shop.clerk", "sum", "times=i:1"))
    check(said(c("at", ref, "shop.clerk", "sum", "times=i:2")) == "ok: 30", "a function: %s" % c("at", ref, "shop.clerk", "sum", "times=i:2"))
    check("this actor is a `shop.clerk`" in said(c("at", ref, "shop.other", "sum", "times=i:2")), "of another kind: %s" % c("at", ref, "shop.other", "sum", "times=i:2"))
    check(said(c.call("clerk_sum", "actor=r:" + ref, "times=i:3")) == "ok: 45", "as an argument: %s" % c.call("clerk_sum", "actor=r:" + ref, "times=i:3"))
    wrong = ref[:32] + ("0" if ref[32] != "0" else "1") + ref[33:]
    r = c("at", wrong, "shop.clerk", "sum", "times=i:2")
    check(r.get("refused") == "INVALID_ENDPOINT", "a Ref of nobody here: %s" % r)
    check("ok" in str(c("release", ref)) or not any(x in c("release", ref) for x in ("failed", "refused", "gone")), "a Release of an actor: %s" % c("release", ref))
    check(said(c("at", ref, "shop.clerk", "sum", "times=i:2")) == "ok: 30", "it is there after that")
    # And for a program of another msqld: a value that has methods.
    check(via(cb, "shop.clerk_new(@{n: 7}).sum(@{times: 3})") == 21, "an actor of the other msqld: %s" % via(cb, "shop.clerk_new(@{n: 7}).sum(@{times: 3})"))
    module(cb, """module far; use service shop;
pub task t() { let a = shop.clerk_new(@{n: 1}); let b = shop.clerk_new(@{n: 2}); assert(a.add(@{n: 10}) == 11); assert(b.sum(@{times: 1}) == 2); assert(a != b);
    assert(shop.clerk_sum(@{actor: $a, times: 2}) == 22); shop.clerk_add(@{actor: $b, n: 1});
    let kind = ""; try { shop.other_sum(@{actor: $a, times: 1}); } catch e { kind = e.kind; } assert(kind == "42804"); }""")
    was = error(cb, "call far.t()")
    check(was is None, "a program with two of them: %s" % (was,))
    # A stop with calls that run: those that have left nothing are refused, and one that has is not answered.
    slow, half = Caller(at, "postgres").of(), Caller(at, "postgres").of()
    slow("start", "postgres.shop", "slow", "ms=i:20000")
    half("start", "postgres.shop", "half", "ms=i:20000")
    payer = one(cb, "select pay.payer_new()")
    q(cb, "select pay.payer_ask('%s', 20000)" % payer)
    soon("three run", lambda: calls_of(ca) == 3, 10)
    # And one whose rows nobody reads.
    idle = Caller(at, "postgres").of()
    idle("start", "postgres.shop", "rows_of", "n=i:50000")
    time.sleep(0.5)
    a.stop(most=8)
    r = slow("wait")
    check(r.get("refused") == "REFUSED" or "gone" in r, "a call that was stopped: %s" % r)
    r = half("wait")
    check("gone" in r, "one that has left something: %s" % r)
    how = "select how from pay.payer_said where actor = '%s'" % payer
    soon("an action that nobody knows of", lambda: one(cb, how), 10)
    check(one(cb, how) == "unknown", "it is told so: %s" % one(cb, how))
    check(str(via(cb, "shop.add(@{a: 1, b: 2})")).startswith("unavailable: "), "nobody is there: %s" % via(cb, "shop.add(@{a: 1, b: 2})"))
    # Both anew.
    b.stop()
    a, b = Server("ends_a", *listen), Server("ends_b")
    ca, cb = connect(a), connect(b)
    check(via(cb, "shop.add(@{a: 1, b: 2})") == 3, "it is there again: %s" % via(cb, "shop.add(@{a: 1, b: 2})"))
    c = Caller(at, "postgres").of()
    check(said(c("at", ref, "shop.clerk", "sum", "times=i:2")) == "ok: 30", "the actor by its old Ref: %s" % c("at", ref, "shop.clerk", "sum", "times=i:2"))
    check(said(c("at", ref, "shop.clerk", "add", "n=i:1")) == "ok: 16", "and an event for it")
    # The caller stops.
    q(ca, "delete from t")
    x = connect(b)

    def waits():
        try:
            x.query("do $reeve$ use service shop; shop.slow(@{ms: 20000}); $reeve$ language reeve")
        except EOFError:
            pass
    t = threading.Thread(target=waits)
    t.start()
    soon("it runs", lambda: calls_of(ca) == 1, 5)
    b.stop(most=8)
    t.join()
    soon("nobody waits for it", lambda: calls_of(ca) == 0, 5)
    # A server that is killed.
    c("start", "postgres.shop", "slow", "ms=i:20000")
    soon("it runs", lambda: calls_of(ca) == 1, 5)
    a.p.kill()
    a.p.wait()
    r = c("wait")
    check("gone" in r, "a server that was killed: %s" % r)
    a = Server("ends_a", *listen)
    c = Caller(at, "postgres").of()
    check(said(c("at", ref, "shop.clerk", "sum", "times=i:1")) == "ok: 16", "the actor after a kill: %s" % c("at", ref, "shop.clerk", "sum", "times=i:1"))
    a.stop()


def strangers():
    """Connections that say no more than that they speak HRPC keep nobody out, and do not stay."""
    a = Server("strangers_a", "--hrpc-listen", "tcp://127.0.0.1:0", "--max-connections", "8", "--hrpc-login", "3", unknown=False)
    ca = connect(a)
    module(ca, Shop)
    at = a.modules[0]
    first = Caller(at, "postgres").of()
    silent = [socket.create_connection(("127.0.0.1", int(at.rsplit(":", 1)[1]))) for _ in range(20)]
    begun = [Caller(at, "-") for _ in range(20)]                   # a session, and no call
    check(sum("gone" in x.opened for x in begun) == 0, "each of them was let in: %s" % [x.opened for x in begun])
    again = Caller(at, "postgres").of()
    check(said(again.call("add", "a=i:1", "b=i:2")) == "ok: 3", "one more comes in: %s" % again.call("add", "a=i:1", "b=i:2"))
    check(said(first.call("add", "a=i:1", "b=i:2")) == "ok: 3", "one that has logged in stays: %s" % first.call("add", "a=i:1", "b=i:2"))
    time.sleep(5)
    left = [x for x in begun if "gone" not in x("names")]
    check(not left, "%d of those who said nothing are still there" % len(left))
    check(said(first.call("add", "a=i:1", "b=i:2")) == "ok: 3", "one that has logged in stays, however long")
    # Those who have a role fill the places: then there is none.
    full = [Caller(at, "postgres").of() for _ in range(6)]
    last = Caller(at, "postgres")
    check("gone" in last.opened or "gone" in last("names"), "a ninth: %s" % last.opened)
    for s in silent:
        s.close()
    for x in [first, again, *begun, *full, last]:
        x.kill()
    a.stop()


ALL = {"strangers": strangers, "calls": calls, "who": who, "certificates": certificates, "changes": changes, "cancels": cancels, "places": places, "ends": ends}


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
    print("ok" if not failures else "%d checks failed" % len(failures), flush=True)
    sys.stderr.flush()
    os._exit(1 if failures else 0)


main()
