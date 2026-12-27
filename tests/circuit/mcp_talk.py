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

"""A machine as a model uses it, by chance (docs/datalog-views-review.md, R7).

  mcp_talk.py --mdatalog PATH [--seeds A:B] [--jobs N] [--only answers|session|garbage]

answers   A random program of tests/datalog/oracle.py over inputs that change: what query says is what the oracle derives, and what why
          and why_not say is checked against the rules, by the oracle again: a rule's rows give the row, what is missing is missing.
session   Rules of phases, states, events, timers and actions, and calls in any order: what only asks changes nothing, what is dropped,
          taken back, gone back over and made again is as it was, a machine in a file that is killed is there again.
garbage   Arguments and lines that are wrong in any way: each has an answer, and the machine is as it was.
"""

import argparse
import concurrent.futures
import json
import os
import pathlib
import random
import signal
import subprocess
import sys
import tempfile
import traceback

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent.parent / "datalog"))
import oracle  # noqa: E402


class Wrong(Exception):
    pass


def no_constant(c):
    raise Wrong("not JSON: " + c)


class Machine:
    def __init__(self, path, *more):
        self.args = [path, "--mcp", *more]
        self.id = 0
        self.log = []
        self.start()

    def start(self):
        self.p = subprocess.Popen(self.args, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        self.line(json.dumps({"jsonrpc": "2.0", "id": 0, "method": "initialize", "params": {
            "protocolVersion": "2025-06-18", "capabilities": {}, "clientInfo": {"name": "talk", "version": "1"}}}).encode())
        self.p.stdin.write(b'{"jsonrpc":"2.0","method":"notifications/initialized"}\n')

    def line(self, b):
        self.p.stdin.write(b + b"\n")
        self.p.stdin.flush()
        r = self.p.stdout.readline()
        if not r:
            raise Wrong("the machine is gone, %s: %s" % (self.p.wait(), self.p.stderr.read()[-1500:].decode(errors="replace")))
        return json.loads(r, parse_constant=no_constant)

    # Whether it was done, and the answer: an object, or a text.
    def call(self, tool, **args):
        self.id += 1
        self.log.append("%s %s" % (tool, json.dumps(args)))
        r = self.line(json.dumps({"jsonrpc": "2.0", "id": self.id, "method": "tools/call", "params": {"name": tool, "arguments": args}}).encode())
        if r.get("id") != self.id:
            raise Wrong("an answer to another call: %s" % r)
        if "error" in r:
            return False, r["error"]["message"]
        text = r["result"]["content"][0]["text"]
        if r["result"].get("isError"):
            return False, text
        return True, json.loads(text, parse_constant=no_constant) if text.startswith("{") else text

    def must(self, tool, **args):
        ok, a = self.call(tool, **args)
        if not ok:
            raise Wrong("%s %s: %s" % (tool, args, a))
        return a

    def end(self):
        self.p.stdin.close()
        self.p.stdout.read()
        err = self.p.stderr.read().decode(errors="replace")
        if self.p.wait(60) != 0:
            raise Wrong("exit code %d: %s" % (self.p.returncode, err[-1500:]))

    def kill(self):
        self.p.send_signal(signal.SIGKILL)
        self.p.wait()


# ---- answers

class Open(str):
    """An open cell, by its name: those of one name are equal, `_` is any."""


# `(1, _, "a b", 0.5)`: its cells, as texts, those of symbols as they are.
def cells(text):
    out, i = [], 1
    while text[i] != ")":
        if text[i] in ", ":
            i += 1
        elif text[i] == '"':
            v, n = json.JSONDecoder().raw_decode(text[i:])
            out.append(v)
            i += n
        else:
            j = i
            while text[j] not in ",)":
                j += 1
            out.append(Open(text[i:j]) if text[i] == "_" else text[i:j])
            i = j
    return out


def typed(row, types):
    return tuple(c if isinstance(c, Open) else int(c) if t == "number" else float(c) if t == "float" else c for c, t in zip(row, types))


def alike(a, b):
    return a == b or isinstance(a, float) and isinstance(b, float) and abs(a - b) <= 1e-12 * max(abs(a), abs(b))


def fits(pattern, row):
    named = {}
    return all(p is None or (p == "_" or alike(named.setdefault(p, c), c) if isinstance(p, Open) else alike(p, c)) for p, c in zip(pattern, row))


# The bodies without alternatives that a body stands for: each is a rule of its own.
def ways(body):
    out = [[]]
    for l in body:
        more = [w for b in l[1] for w in ways(b)] if l[0] == "or" else [[l]]
        out = [a + b for a in out for b in more]
    return out


# The atoms that stand in the body itself, on the rows that were told.
def over_told(body):
    return [("atom", l[1] + "'", l[2]) if l[0] == "atom" else l for l in body]


class Answers:
    def __init__(self, seed, path):
        self.r = random.Random(seed)
        self.p = oracle.Gen(self.r)
        self.m = Machine(path)
        self.types = {x.name: x.types for x in self.p.rels}
        self.checked = [0, 0]

    def run(self):
        r, p, m = self.r, self.p, self.m
        decls = "".join(".decl %s(%s) input\n" % (t.name, ", ".join("c%d: %s" % (i, x) for i, x in enumerate(t.types))) for t in p.base)
        a = m.must("add", text=decls + p.text(), source="p")
        if a["refused"]:
            raise Wrong("refused: %s" % a["refused"])
        # Each has the text that it would have been given by alone; one that is there twice, by other names maybe, has one number.
        again = sum("is there already" in n for n in a["notes"])
        numbers = {x["text"]: x["number"] for x in m.must("program", limit=10000)["rules"]}
        self.rules = {}
        for rule in p.rules:
            bodies = ways(rule[2])
            for body in bodies if len(bodies) > 1 else [rule[2]]:
                text = "%s(%s) :- %s." % (rule[0], ", ".join(map(oracle.show, rule[1])), oracle.show_body(body))
                if text in numbers:
                    self.rules[numbers[text]] = (rule[0], rule[1], bodies[0] if len(bodies) == 1 else body)
                elif again > 0:
                    again -= 1
                else:
                    raise Wrong("no rule has the text %s: %s" % (text, numbers))
        tables = {t.name: set(p.rows(t)) for t in p.base}
        given = [(n, x) for n in tables for x in sorted(tables[n], key=str)]
        for step in range(r.randint(1, 3)):
            if step:
                for n in tables:
                    new = set(list(p.rows(next(t for t in p.base if t.name == n)))[:3]) - tables[n]
                    old = {x for x in tables[n] if r.random() < 0.3}
                    given += [(n, x) for x in sorted(new, key=str)]
                    if old:
                        gone = m.must("remove", text=" ".join(self.fact(n, x) for x in sorted(old, key=str)))
                        if gone["refused"]:
                            raise Wrong("not removed: %s" % gone)
                    tables[n] = (tables[n] - old) | new
            ok, a = m.call("step", facts=" ".join(self.fact(n, x) for n, x in given))
            if not ok:
                if "a step's work went over" in a:
                    return                  # too large a program
                raise Wrong("step: " + a)
            given = []
            try:
                self.db = oracle.evaluate(p, tables)
            except oracle.TooMany:
                return
            self.compare()

    def fact(self, name, row):
        return "%s(%s)." % (name, ", ".join(map(oracle.text_of, row)))

    def compare(self):
        r = self.r
        for rel in self.p.rels:
            a = self.m.must("query", pattern=rel.name, limit=10000)
            got = [tuple(oracle.real(c) if t == "float" else c for c, t in zip(x, rel.types)) for x in a["rows"]]
            d = oracle.difference(self.db[rel.name], got)
            if d:
                raise Wrong("%s: %s" % (rel.name, d))
            rows = sorted(self.db[rel.name], key=str)
            for row in r.sample(rows, min(3, len(rows))):
                self.why(rel, row)
            for _ in range(3):
                row = list(r.choice(rows)) if rows and r.random() < 0.7 else [self.p.constant(t)[1] for t in rel.types]
                if r.random() < 0.8:
                    i = r.randrange(len(row))
                    row[i] = self.p.constant(rel.types[i])[1]
                if r.random() < 0.3:
                    row[r.randrange(len(row))] = None
                self.why_not(rel, tuple(row))

    def nodes(self, tool, rel, row):
        text = "%s(%s)" % (rel.name, ", ".join("_" if c is None else oracle.text_of(c) for c in row))
        a = self.m.must(tool, row=text, **{"as": "rows", "depth": 1000})
        nodes = [dict(zip(a["columns"], x), kids=[]) for x in a["rows"]]
        for n in nodes:
            if n["parent"] is not None:
                nodes[n["parent"]]["kids"].append(n)
            n["cells"] = typed(cells(n["row"]), self.types[n["relation"]]) if n["row"] and n["relation"] else None
        return text, nodes, a

    def same(self, a, b):
        return a is not None and len(a) == len(b) and all(map(alike, a, b))

    def there(self, name, row):
        return row in self.db[name] or any(self.same(row, x) for x in self.db[name])

    # Whether the rule gives the row with no more than these rows for its atoms.
    def gives(self, rule, row, told):
        db = oracle.Db(self.db)
        for n in self.types:
            db[n + "'"] = {x for x in self.db[n] if any(self.same(t, x) for t in told.get(n, []))}
        for env in oracle.solve(over_told(rule[2]), {}, db):
            try:
                if self.same(tuple(oracle.value(a, env) for a in rule[1]), row):
                    return True
            except oracle.Fail:
                pass
        return False

    def why(self, rel, row):
        text, nodes, _ = self.nodes("why", rel, row)
        self.checked[0] += 1
        if nodes[0]["kind"] not in ("derived", "given") or not self.same(nodes[0]["cells"], row):
            raise Wrong("why %s: its first is %s" % (text, nodes[0]))
        for n in nodes:
            if n["kind"] in ("derived", "given", "again") and not self.there(n["relation"], n["cells"]):
                raise Wrong("why %s: %s is not there" % (text, n))
            if n["kind"] == "absent" and any(fits(n["cells"], x) for x in self.db[n["relation"]]):
                raise Wrong("why %s: %s is there" % (text, n))
            if n["kind"] == "derived" and n["rule"] in self.rules:
                told = {}
                for k in n["kids"]:
                    if k["kind"] in ("derived", "given", "again"):
                        told.setdefault(k["relation"], []).append(k["cells"])
                if not self.gives(self.rules[n["rule"]], n["cells"], told):
                    raise Wrong("why %s: the rule of %s does not give it by %s" % (text, {**n, "kids": 0}, told))
            if n["kind"] not in ("derived", "given", "again", "absent", "aggregate", "member"):
                raise Wrong("why %s: %s" % (text, n))

    def why_not(self, rel, row):
        text, nodes, a = self.nodes("why_not", rel, row)
        if any(fits(row, x) for x in self.db[rel.name]):
            if nodes[0]["kind"] not in ("derived", "given"):
                raise Wrong("why_not %s: it is there, and is told as %s" % (text, nodes[0]))
            return
        self.checked[1] += 1
        if nodes[0]["kind"] != "missing":
            raise Wrong("why_not %s: it is not there, and is told as %s" % (text, nodes[0]))
        ours = [n for n, rule in self.rules.items() if rule[0] == rel.name]
        near = [k for k in nodes[0]["kids"] if k["kind"] == "nearly"]
        if rel.group and not nodes[0]["more"] and len(near) + a.get("other_heads", 0) != len(ours):
            raise Wrong("why_not %s: %d rules told, %d with other heads, there are %d" % (text, len(near), a.get("other_heads", 0), len(ours)))
        for n in near:
            if n["rule"] not in ours:
                raise Wrong("why_not %s: %s is no rule of it" % (text, n))
            bad = [k for k in n["kids"] if k["kind"] in ("lacks", "against", "fails")]
            if not bad:
                raise Wrong("why_not %s: rule %d lacks nothing" % (text, n["rule"]))
            for k in n["kids"]:
                if k["cells"] is None:
                    continue
                here = any(fits(k["cells"], x) for x in self.db[k["relation"]])
                if k["kind"] in ("holds", "against") and not here:
                    raise Wrong("why_not %s: %s is not there" % (text, k))
                if k["kind"] == "lacks" and here:
                    raise Wrong("why_not %s: %s is there" % (text, k))
                for x in k["kids"]:
                    if x["kind"] == "near" and x["cells"] is not None and not self.there(x["relation"], x["cells"]):
                        raise Wrong("why_not %s: %s is not there" % (text, x))


# ---- sessions

RELS = {"s": "state", "r": "state", "e": "event", "f": "event", "t": "timer", "i": "input", "j": "input", "a": "action", "d": "", "g": "", "q": "demand"}
KEPT = [n for n, k in RELS.items() if k != "demand"]


class Session:
    def __init__(self, seed, path):
        self.r = random.Random(seed)
        self.dir = tempfile.TemporaryDirectory()
        self.stored = self.r.random() < 0.4
        self.m = Machine(path, *(["--store", self.dir.name + "/m"] if self.stored else []))
        self.depth = 0
        self.texts = []

    def atom(self, names, bound, fresh, sign=""):
        r = self.r
        args = []
        for _ in range(2):
            c = r.random()
            if c < 0.55 and bound:
                args.append(r.choice(sorted(bound)))
            elif c < 0.8 and fresh:
                v = r.choice("xyzuv")
                bound.add(v)
                args.append(v)
            elif c < 0.9:
                args.append(str(r.randint(0, 4)))
            else:
                args.append("_")
        return "%s%s(%s)" % (sign, r.choice(names), ", ".join(args))

    def rule(self):
        r = self.r
        bound, body = set(), []
        for _ in range(r.randint(1, 3)):
            c = r.random()
            body.append(self.atom(["e", "f", "t"], bound, True) if c < 0.35 else self.atom(["s", "r"], bound, True, r.choice(["+", "-"])) if c < 0.5 else
                        self.atom(["s", "r", "i", "j", "d", "g", "q"], bound, True))
        if r.random() < 0.3:
            body.append(self.atom(["s", "i", "d", "q", "e"], bound, False, "!"))
        if r.random() < 0.3 and bound:
            body.append("%s %s %d" % (r.choice(sorted(bound)), r.choice(["<", ">", "!=", "<="]), r.randint(0, 5)))
        if r.random() < 0.15:
            body.append("n = count : { %s }" % self.atom(["s", "i", "d"], set(bound), True))
            bound.add("n")
        if r.random() < 0.15:
            v = r.choice("xk")
            body.append("%s = %d" % (v, r.randint(0, 4)))
            bound.add(v)
        if r.random() < 0.15 and bound:
            body.append("(%s; %s)" % (self.atom(["s", "i", "j", "d"], set(bound), False), "%s > %d" % (r.choice(sorted(bound)), r.randint(0, 4))))
        vs = sorted(bound) or ["1"]
        x, y = r.choice(vs), r.choice(vs)
        c = r.random()
        head = ("%s%s(%s, %s)" % (r.choice("++-"), r.choice("sr"), x, y) if c < 0.35 else "a(%s, %s)" % (x, y) if c < 0.5 else "%s(%s, %s)" % (r.choice("dgq"), x, y) if c < 0.85 else
                "e(%s, %s)" % (x, y) if c < 0.9 else "t(w + %d, %s)" % (r.randint(1, 3), x))
        if head.startswith("t("):
            body.append("now(w)")
        if head.startswith("e("):
            body.append("%s < 3" % x if x != "1" else "now(_)")
        return ".phase %s\n%s :- %s.\n" % (r.choice(["one", "two"]), head, ", ".join(body))

    def facts(self):
        r = self.r
        out = []
        for _ in range(r.randint(1, 4)):
            n = r.choice(["e", "f", "i", "j", "s", "r", "t"])
            x = r.randint(0, 4) if n != "t" else (self.time or 0) + r.randint(0, 3)
            out.append("%s(%d, %d)." % (n, x, r.randint(0, 4)))
        return " ".join(out)

    def all(self):
        m = self.m
        out = {n: sorted(m.must("query", pattern=n, limit=10000)["rows"]) for n in KEPT}
        p = m.must("program", limit=10000)
        out["rules"] = [(x["number"], x["phase"], x["place"], x["text"], x.get("times")) for x in p["rules"]]
        out["notes"] = sorted(m.must("notes", limit=10000)["notes"])
        h = m.must("history", limit=10000)
        out["steps"] = h["steps"]
        out["ahead"] = h["ahead"]
        return out

    def differ(self, a, b, what, but=()):
        for k in a:
            if k not in but and a[k] != b[k]:
                raise Wrong("%s: %s was %s, is %s" % (what, k, str(a[k])[:600], str(b[k])[:600]))

    def row(self, wild):
        r = self.r
        return "%s(%s)" % (r.choice(sorted(RELS)), ", ".join("_" if wild and r.random() < 0.3 else str(r.randint(0, 4)) for _ in range(2)))

    # What only asks.
    def ask(self):
        r, m = self.r, self.m
        c = r.randrange(9)
        if c == 0:
            return m.call("query", pattern=self.row(True), limit=r.randint(1, 5))
        if c == 1:
            return m.call("why", row=self.row(False), **{"as": r.choice(["text", "rows"]), "depth": r.randint(0, 5)})
        if c == 2:
            return m.call("why_not", row=self.row(True), **{"as": r.choice(["text", "rows"])})
        if c == 3:
            return m.call("check", text=self.rule() + self.rule())
        if c == 4:
            return m.call("what_if", text=self.facts() + "\n" + (self.rule() if r.random() < 0.5 else ""), limit=r.randint(1, 100))
        if c == 5:
            return m.call("differs", limit=r.randint(1, 100))
        if c == 6:
            return m.call("program", relation=r.choice(sorted(RELS)))
        if c == 7:
            return m.call("notes", limit=1)
        return m.call("program", after=r.randint(0, 9), limit=r.randint(1, 4))

    def add(self):
        t = self.rule()
        self.texts.append(t)
        return self.m.call("add", text=t)

    # One that changes something; whether a step was made.
    def do(self):
        r, m = self.r, self.m
        c = r.random()
        if c < 0.2:
            self.add()
        elif c < 0.35:
            m.call("add", text=self.facts())
        elif c < 0.42 and self.texts:
            m.call("remove", text=r.choice(self.texts))
        elif c < 0.47:
            m.call("remove", numbers=[r.randint(1, 30)])
        elif c < 0.5:
            m.call("remove", text=self.facts())
        else:
            ok, a = m.call("step", facts=self.facts(), once=r.random() < 0.3, **({"time": (self.time or 0) + r.randint(0, 3)} if r.random() < 0.5 else {}))
            if ok:
                self.time = a["steps"][-1]["time"]

    def run(self):
        r, m = self.r, self.m
        self.time = None
        m.must("add", text="".join(".decl %s(x: number, y: number) %s\n" % x for x in RELS.items()) + ".phase one\n.phase two\n")
        m.must("limits", levels=200, work=200000)
        for _ in range(6):
            self.add()
        for _ in range(25):
            c = r.random()
            if c < 0.4:
                self.do()
            elif c < 0.65:
                before = self.all()
                ok, a = self.ask()
                self.differ(before, self.all(), "a question")
            elif c < 0.75:
                # A supposition, and it is dropped.
                before = self.all()
                time = self.time
                m.must("suppose")
                for _ in range(r.randint(1, 4)):
                    self.do() if r.random() < 0.7 else self.ask()
                if r.random() < 0.5:
                    m.must("drop")
                    self.time = time
                    self.differ(before, self.all(), "dropped")
                else:
                    m.must("keep")
            elif c < 0.85:
                # Back, and forward again.
                m.call("step")
                m.call("step", facts=self.facts())
                before = self.all()
                kept = len(before["steps"])
                n = r.randint(1, 3)
                if n > kept or m.must("query", pattern="now")["row_count"] == 0:
                    continue
                ok, a = m.call("back", steps=n)
                if not ok:
                    continue
                if r.random() < 0.5:
                    self.ask()
                m.must("forward", steps=n)
                self.differ(before, self.all(), "back and forward by %d" % n)
                self.time = before["steps"][-1]["time"]
            elif c < 0.9:
                # What was given since the step is taken back.
                ok, a = m.call("step", facts=self.facts())
                if not ok:
                    continue
                self.time = a["steps"][-1]["time"]
                before = self.all()
                self.add()
                m.call("add", text=self.facts())
                m.call("remove", numbers=[r.randint(1, 20)])
                m.must("take_back")
                self.differ(before, self.all(), "taken back")
            elif self.stored:
                before = self.all()
                if r.random() < 0.5:
                    m.kill()
                else:
                    m.end()
                m.start()
                m.must("limits", levels=200, work=200000)
                self.differ(before, self.all(), "opened again", ("steps", "ahead"))


# ---- garbage

VALUES = [None, True, False, 0, -1, 1, 1.5, 1e300, 2**63 - 1, -2**63, 2**64, 10**40, "", "x", "_", "now", "e(1, 2)", "e(1, 2).", "e(", "\u0000", "é", "e(_, _)", "sys_fired",
          "e(1, 2) :- e(1, 2)", [], [1], ["1"], [None], {}, {"a": 1}, "e(1, 2, 3)", ".decl e(x: number)", ".include \"/etc/passwd\"", ".input e", "a" * 100000, [[]] * 1000,
          "e(" + "(" * 3000 + "1" + ")" * 3000 + ", 2)", "// ", "/*", "\"", "e(9223372036854775808, 0)", "e(\"a\", 1)", "e(1.5, 0)", "s(1, 2)", "q(1, _)", "t(1, 1)"]
LINES = [b"", b"{", b"[]", b"null", b"1", b'"x"', b"{}", b'{"jsonrpc":"2.0"}', b'{"jsonrpc":"2.0","id":1}', b'{"jsonrpc":"2.0","id":1,"method":"nothing"}', b"\xff\xfe", b"\x00",
         b'{"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"add","arguments":{"text":"\\ud800"}}}',
         b'{"jsonrpc":"2.0","id":1,"method":"tools/call"}', b'{"jsonrpc":"2.0","id":1,"method":"tools/call","params":[]}', b'{"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":1}}',
         b'{"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"step","arguments":[1]}}', b'{"jsonrpc":"2.0","id":{},"method":"tools/list"}',
         b'{"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"step","arguments":"x"}}', b"[" * 5000, b'{"a":' * 5000, b'{"id":1,"id":2,"method":"ping","jsonrpc":"2.0"}',
         b'{"jsonrpc":"1.0","id":"x","method":"ping"}', b'{"jsonrpc":"2.0","id":1.5,"method":"ping"}', b'{"jsonrpc":"2.0","id":1,"method":"ping","params":null}']
TOOLS = {"add": ["text", "source"], "remove": ["text", "numbers"], "check": ["text"], "step": ["time", "facts", "once", "limit"], "query": ["pattern", "limit"], "why": ["row", "depth", "as"],
         "why_not": ["row", "depth", "as"], "program": ["relation", "after", "limit"], "notes": ["limit"], "take_back": [], "what_if": ["text", "time", "limit"], "suppose": [], "drop": [], "keep": [],
         "differs": ["relation", "limit"], "history": ["keep", "limit"], "back": ["steps"], "forward": ["steps", "limit"], "limits": ["levels", "work"], "nothing": ["x"], "": []}


class Garbage(Session):
    def run(self):
        r, m = self.r, self.m
        self.time = None
        m.must("add", text="".join(".decl %s(x: number, y: number) %s\n" % x for x in RELS.items()) + ".phase one\n.phase two\n")
        m.must("limits", levels=200, work=200000)
        for _ in range(4):
            self.add()
        for _ in range(60):
            c = r.random()
            if c < 0.2:
                line = r.choice(LINES)
                if r.random() < 0.3:
                    line = bytearray(json.dumps({"jsonrpc": "2.0", "id": 7, "method": "tools/call", "params": {"name": "add", "arguments": {"text": self.rule()}}}).encode())
                    for _ in range(r.randint(1, 4)):
                        line[r.randrange(len(line))] = r.choice(b'{}[]",:\\0a\x01\xc3')
                    line = bytes(line)
                # Something that asks for no answer has none, so another that does goes after it.
                m.p.stdin.write(line + b"\n")
                m.p.stdin.write(b'{"jsonrpc":"2.0","id":"after","method":"ping"}\n')
                m.p.stdin.flush()
                m.log.append(repr(line[:300]))
                for _ in range(4):
                    a = m.p.stdout.readline()
                    if not a:
                        raise Wrong("the machine is gone, %s: %s" % (m.p.wait(), m.p.stderr.read()[-1500:].decode(errors="replace")))
                    if json.loads(a, parse_constant=no_constant).get("id") == "after":
                        break
                else:
                    raise Wrong("no answer after %r" % line[:200])
            elif c < 0.8:
                tool = r.choice(sorted(TOOLS))
                args = {k: r.choice(VALUES) for k in TOOLS[tool] if r.random() < 0.8}
                if r.random() < 0.1:
                    args["more"] = 1
                if tool == "step" and isinstance(args.get("time"), int):
                    args["time"] = min(args["time"], 1000 + r.randint(0, 5))
                if tool == "limits":
                    args = {k: v for k, v in args.items() if not isinstance(v, int) or v < 200000}
                before = self.all()
                ok, a = m.call(tool, **args)
                if not ok and tool != "step":
                    self.differ(before, self.all(), "refused: %s %s" % (tool, str(args)[:300]), ("notes",))
                if tool == "limits":
                    m.must("limits", levels=200, work=200000)
                if tool == "history":
                    m.must("history", keep=1000)
            else:
                self.do()


def one(seed, args, kind):
    s = {"answers": Answers, "session": Session, "garbage": Garbage}[kind](seed, args.mdatalog)
    try:
        try:
            s.run()
            s.m.end()
        except Wrong as e:
            return seed, kind, str(e), s.m.log
        except Exception:       # a fault of this file, or a pipe that broke
            return seed, kind, traceback.format_exc(), s.m.log
        return seed, kind, None, getattr(s, "checked", None)
    finally:
        if s.m.p.poll() is None:
            s.m.p.kill()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--mdatalog", required=True)
    ap.add_argument("--seeds", default="1:40")
    ap.add_argument("--jobs", type=int, default=4)
    ap.add_argument("--only", choices=["answers", "session", "garbage"])
    args = ap.parse_args()
    args.mdatalog = os.path.abspath(args.mdatalog)
    a, b = map(int, args.seeds.split(":"))
    bad, checked = 0, [0, 0]
    with concurrent.futures.ProcessPoolExecutor(args.jobs) as pool:
        for f in [pool.submit(one, seed, args, kind) for seed in range(a, b + 1) for kind in ([args.only] if args.only else ["answers", "session", "garbage"])]:
            seed, kind, wrong, log = f.result()
            if wrong:
                bad += 1
                print("%s, seed %d: %s\n  %s" % (kind, seed, wrong, "\n  ".join(str(x)[:1500] for x in log[-40:])), flush=True)
            elif log:
                checked = [x + y for x, y in zip(checked, log)]
    print("%d seeds, %d wrong; %d answers of why and %d of why_not checked" % (b + 1 - a, bad, *checked))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
