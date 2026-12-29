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

# The clock of the incremental views (docs/sql-views-time-design.md, 4): rows go and come with nobody
# writing, those who listen are told; a writer that stands in the way delays it and nothing else; a
# failed step is said once and does not end the clock; what was due while the server was down is made
# after its start; a server stops while the clock waits.
#
#   clock_test.py MSQLD WORKDIR STORE

import os
import sys
import time

sys.argv = sys.argv[:4]
_src = open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "changes_test.py")).read()
exec(compile(_src[:_src.index("\ndef one_by_one():")], "changes_test.py", "exec"))


def rows(c, sql="SELECT id FROM last ORDER BY 1"):
    return [r[0] for r in q(c, sql)]


def main():
    s = Server()
    c = s.client()
    q(c, "CREATE TABLE ev(id int, at timestamptz, v int); CREATE TABLE other(x int)")
    q(c, "CREATE DATABASE second")
    q(c, "CREATE MATERIALIZED VIEW last WITH (incremental = true) AS SELECT id FROM ev WHERE at > now() - interval '2 seconds';"
         "CREATE MATERIALIZED VIEW later WITH (incremental = true) AS SELECT id FROM ev WHERE at <= now() - interval '2 seconds'")
    l = Listener(s, "SELECT * FROM changes_of('last')")
    until("it listens", lambda: listening(c) == 1)
    q(c, "INSERT INTO ev VALUES (1, now(), 1)")
    at = time.time()
    r = l.next()
    check((r[0], r[2]) == ("1", "1"), "the row that came: %r" % (r,))
    r = l.next()
    took = time.time() - at
    check((r[0], r[2]) == ("-1", "1"), "the row that went by itself: %r" % (r,))
    check(1.8 < took < 5, "it went after %.1f s" % took)
    check(rows(c, "SELECT id FROM later") == ["1"], "and came to the other view")
    print("a row of two seconds went after %.1f s" % took, flush=True)

    # Another's transaction has the writer: the clock waits for it, the other database's does not.
    d = Client(s.port, user="postgres", params={"database": "second"})
    q(d, "CREATE TABLE ev(id int, at timestamptz);"
         "CREATE MATERIALIZED VIEW last WITH (incremental = true) AS SELECT id FROM ev WHERE at > now() - interval '2 seconds'")
    w = s.client()
    q(c, "INSERT INTO ev VALUES (2, now(), 1)")
    q(d, "INSERT INTO ev VALUES (5, now())")
    q(w, "BEGIN; INSERT INTO other VALUES (1)")
    until("the other database's clock goes on", lambda: rows(d) == [])
    time.sleep(1)
    check(rows(c) == ["2"], "a row stays while the writer is taken: %r" % rows(c))
    q(w, "COMMIT")
    until("the row goes when the writer is free", lambda: rows(c) == [])

    # An error of a row that comes due: said, tried again, over with the row.
    q(c, "CREATE MATERIALIZED VIEW q WITH (incremental = true) AS SELECT id, 10 / v AS n FROM ev WHERE id >= 10 AND at <= now()")
    q(c, "INSERT INTO ev VALUES (10, now() + interval '1 second', 0)")
    until("the error is told", lambda: q(c, "SELECT error FROM memoria_view_circuit") == [("division by zero",)])
    time.sleep(3)
    s.err.seek(0)
    said = [x for x in s.err.read().splitlines() if "do not follow the time" in x]
    check(len(said) == 1 and "division by zero" in said[0], "said once: %r" % said)
    q(c, "DELETE FROM ev WHERE id = 10")
    q(c, "INSERT INTO ev VALUES (11, now() + interval '1 second', 5)")
    until("the clock goes on after errors", lambda: rows(c, "SELECT n FROM q WHERE id = 11") == ["2"], 30)
    check(q(c, "SELECT error FROM memoria_view_circuit") == [(None,)], "no error any more")

    # Down while rows come due.
    q(c, "INSERT INTO ev VALUES (3, now(), 1), (4, now() + interval '1 hour', 1)")
    q(c, "CHECKPOINT")
    if STORE == "memory":
        s.stop()
    else:
        s.p.kill()
        s.p.wait()
    time.sleep(2)
    s = Server()
    c = s.client()
    until("what was due while the server was down", lambda: rows(c) == ["4"])
    check("3" in rows(c, "SELECT id FROM later"), "it came to the other view")
    time.sleep(2)
    n = q(c, "SELECT time FROM memoria_view_circuit")
    time.sleep(2)
    check(q(c, "SELECT time FROM memoria_view_circuit") == n, "no steps with nothing due")

    # The clock waits for a writer as the server stops.
    q(c, "INSERT INTO ev VALUES (6, now(), 1)")
    w = s.client()
    q(w, "BEGIN; INSERT INTO other VALUES (1)")
    time.sleep(4)
    took = s.stop()
    check(took < 10, "a server whose clock waits stops in %.1f s" % took)
    s = Server()
    c = s.client()
    q(c, "DROP DATABASE second")
    s.stop()


main()
if failures:
    raise SystemExit("%d failures" % len(failures))
print("ok")
