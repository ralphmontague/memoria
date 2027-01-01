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

# What a group costs msqld (docs/msqld-copies-design.md, 15): the same transactions on a server alone and on one that leads a group of
# three, all on this machine: commits a second, how long a client waits for one, and the processors' time of each server for a commit.
#
#   msqld_copies_bench.py MSQLD WORKDIR [SECONDS=5] [plain | certificates]
#
# WORKDIR has the databases: in /dev/shm a flush costs nothing, on a disk it is most of the time.

import multiprocessing
import os
import shutil
import sys
import time

multiprocessing = multiprocessing.get_context("fork")      # the clients take the server as it is
MSQLD, WORK = sys.argv[1], sys.argv[2]
SECONDS = float(sys.argv[3]) if len(sys.argv) > 3 else 5.0
KIND = sys.argv[4] if len(sys.argv) > 4 else "plain"      # the connections between the servers (docs/group-links-design.md)

_path = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "tests", "msqld", "copies_test.py")
_src = open(_path).read()
_ns = {"__name__": "msqld_copies_bench", "__file__": _path}
sys.argv = [_path, MSQLD, WORK, KIND]
exec(compile(_src[:_src.rindex("\nmain()")], "copies_test.py", "exec"), _ns)
Server, Group, connect, q = _ns["Server"], _ns["Group"], _ns["connect"], _ns["q"]

SETUP = "CREATE TABLE t(id bigint PRIMARY KEY, a int, s text)"
WORKS = [
    ("INSERT of a row", lambda me, i: "INSERT INTO t VALUES (%d, %d, 'some text of a row')" % (me * 10**9 + i, i)),
    ("UPDATE of a row", lambda me, i: "UPDATE t SET a = a + 1 WHERE id = %d" % (me * 10**9 + 1 + i % 100)),
    ("INSERT of 1000 rows", lambda me, i: "INSERT INTO t SELECT %d + x, x, 'some text of a row' FROM generate_series(1, 1000) x"
                                          % ((me + 1000) * 10**9 + i * 1000)),
]


def client(server, me, work, start, till, out):
    c = connect(server, "app")
    waits = []
    while time.time() < start:
        time.sleep(0.001)
    i = 0
    while time.time() < till:
        i += 1
        t = time.perf_counter()
        q(c, work(me, i))
        waits.append(time.perf_counter() - t)
    c.terminate()
    out.put(waits)


def spent(p):
    f = open("/proc/%d/stat" % p.p.pid).read().rsplit(")", 1)[1].split()
    return (int(f[11]) + int(f[12])) / os.sysconf("SC_CLK_TCK")


base = 0


def measure(what, server, others=()):
    global base
    for name, work in WORKS:
        for clients in (1, 8, 32):
            if clients == 32 and "1000" in name:
                continue
            base += 0 if name.startswith("UPDATE") else 100     # rows of the clients before are updated
            out = multiprocessing.Queue()
            start = time.time() + 0.5
            ps = [multiprocessing.Process(target=client, args=(server, base + n, work, start, start + SECONDS, out)) for n in range(clients)]
            for p in ps:
                p.start()
            time.sleep(max(0, start - time.time()))
            before = [spent(s) for s in (server, *others)]
            waits = sorted(w for _ in ps for w in out.get())
            for p in ps:
                p.join()
            cpu = [(spent(s) - b) / len(waits) * 1e6 for s, b in zip((server, *others), before)]
            print("%-8s %-20s %7d %12.0f %10.3f %10.3f %10.0f %s" % (what, name, clients, len(waits) / SECONDS, waits[len(waits) // 2] * 1000,
                  waits[len(waits) * 99 // 100] * 1000, cpu[0], " ".join("%.0f" % x for x in cpu[1:])), flush=True)


def main():
    shutil.rmtree(WORK, ignore_errors=True)
    os.makedirs(WORK)
    print("%-8s %-20s %7s %12s %10s %10s %10s %s" % ("", "", "clients", "commits/s", "median, ms", "99%, ms", "CPU, us", "the others'"))
    s = Server("--data", os.path.join(WORK, "alone"))
    c = connect(s)
    q(c, "CREATE DATABASE app")
    c.terminate()
    c = connect(s, "app")
    q(c, SETUP)
    c.terminate()
    measure("alone", s)
    s.stop()
    g = Group("g")
    g.start(1, 2, 3)
    n = g.leader("app")
    c = connect(g.servers[n], "app")
    q(c, SETUP)
    c.terminate()
    measure("group", g.servers[n], [g.servers[m] for m in g.followers("app")])
    g.stop()
    shutil.rmtree(WORK, ignore_errors=True)


try:
    main()
finally:
    for left in _ns["running"]:
        if left.p.poll() is None:
            left.p.kill()
