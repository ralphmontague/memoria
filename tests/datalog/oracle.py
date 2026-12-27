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

# Random programs against an evaluation that shares nothing with the engines (docs/datalog-views-review.md, R6): the one below
# takes the rules as trees and derives until nothing is new. A seed makes a program over SQL tables, of larger shapes than
# dldiff.py's: recursions through several relations, negations, aggregates with groups, in one another and with witnesses,
# alternatives, ranges, computed arguments. Each of its outputs is
#
#   a computed view, read whole, asked by constants, from a join and from a correlated subquery (magic sets);
#   a materialized view, refreshed;
#   an incremental one, after each of some changes of the tables, a part of them taken back;
#
# and the program with the tables' rows as facts is run by mdatalog, in batch and as a machine.
#
#   oracle.py --msql PATH --mdatalog PATH [--seeds A:B] [--jobs N] [--keep DIR]

import argparse
import collections
import concurrent.futures
import math
import os
import random
import subprocess
import sys
import tempfile

SQL = {"number": "bigint", "float": "double precision", "symbol": "text"}
WORDS = ["", "a", "ab", "b", "ba", "c d", "e", "12", "-3", "x'y"]
FLOATS = [0.0, 0.5, 1.0, 1.25, -1.5, 3.0, 0.1, 2.0]


class Fail(Exception):
    pass


# ---- values

def wrap(n):
    return (n + 2**63) % 2**64 - 2**63


def div(a, b):
    if b == 0:
        raise Fail
    return wrap(abs(a) // abs(b) * (1 if (a < 0) == (b < 0) else -1))


def real(x):
    return x + 0.0


def call(fn, t, a):
    if fn == "+":
        return a[0] + a[1] if t == "symbol" else wrap(a[0] + a[1]) if t == "number" else real(a[0] + a[1])
    if fn == "-":
        return wrap(a[0] - a[1]) if t == "number" else real(a[0] - a[1])
    if fn == "*":
        return wrap(a[0] * a[1]) if t == "number" else real(a[0] * a[1])
    if fn == "/":
        if t == "number":
            return div(a[0], a[1])
        return real(a[0] / a[1])
    if fn == "%":
        if a[1] == 0:
            raise Fail
        return a[0] - a[1] * div(a[0], a[1])
    if fn == "neg":
        return wrap(-a[0]) if t == "number" else real(-a[0])
    if fn == "max":
        return max(a, key=order)
    if fn == "min":
        return min(a, key=order)
    if fn == "cat":
        return "".join(a)
    if fn == "strlen":
        return len(a[0].encode())
    if fn == "substr":
        s = a[0]
        return s[a[1]:a[1] + a[2]] if 0 <= a[1] <= len(s) and a[2] >= 0 else ""
    if fn == "to_string":
        return str(a[0])
    if fn == "to_number":
        try:
            return wrap(int(a[0]))
        except ValueError:
            raise Fail
    if fn == "to_float":
        return float(a[0])
    if fn == "bxor":
        return a[0] ^ a[1]
    if fn == "band":
        return a[0] & a[1]
    raise AssertionError(fn)


def order(v):
    return v.encode() if isinstance(v, str) else v


def compare(op, a, b):
    a, b = order(a), order(b)
    return {"=": a == b, "!=": a != b, "<": a < b, "<=": a <= b, ">": a > b, ">=": a >= b}[op]


# ---- trees
#
# An expression: ("v", name, type), ("c", value, type), ("f", functor, type, args), ("_",).
# A literal: ("atom", rel, args), ("not", rel, args), ("cmp", op, a, b), ("agg", var, fn, target, body, witnesses),
# ("or", bodies), ("range", var, from, to), ("contains", a, b).

def text_of(v):
    if isinstance(v, str):
        return '"%s"' % v
    if isinstance(v, float):
        return repr(v)
    return str(v)


def show(e):
    if e[0] == "_":
        return "_"
    if e[0] == "v":
        return e[1]
    if e[0] == "c":
        return text_of(e[1]) if not (isinstance(e[1], (int, float)) and e[1] < 0) else "(%s)" % text_of(e[1])
    fn, args = e[1], [show(a) for a in e[3]]
    if fn == "neg":
        return "-(%s)" % args[0]
    if fn in ("+", "-", "*", "/", "%", "band", "bxor"):
        return "(%s %s %s)" % (args[0], fn, args[1])
    return "%s(%s)" % (fn, ", ".join(args))


def show_literal(l):
    k = l[0]
    if k in ("atom", "not"):
        return "%s%s(%s)" % ("!" if k == "not" else "", l[1], ", ".join(show(a) for a in l[2]))
    if k == "cmp":
        return "%s %s %s" % (show(l[2]), l[1], show(l[3]))
    if k == "contains":
        return "contains(%s, %s)" % (show(l[1]), show(l[2]))
    if k == "range":
        return "%s = range(%s, %s)" % (l[1], show(l[2]), show(l[3]))
    if k == "agg":
        return "%s = %s%s : { %s }" % (l[1] or "_", l[2], " " + show(l[3]) if l[3] else "", show_body(l[4]))
    return "(%s)" % "; ".join(show_body(b) for b in l[1])


def show_body(b):
    return ", ".join(show_literal(l) for l in b)


def names(e, out):
    if e[0] == "v":
        if e[1] not in out:
            out.append(e[1])
    elif e[0] == "f":
        for a in e[3]:
            names(a, out)


def names_in(body, out):
    for l in body:
        k = l[0]
        if k in ("atom", "not"):
            for a in l[2]:
                names(a, out)
        elif k in ("cmp", "contains"):
            for a in l[-2:]:
                names(a, out)
        elif k == "range":
            for a in (("v", l[1]), l[2], l[3]):
                names(a, out)
        elif k == "agg":
            if l[1]:
                names(("v", l[1]), out)
            if l[3]:
                names(l[3], out)
            names_in(l[4], out)
        else:
            for b in l[1]:
                names_in(b, out)
    return out


# ---- the evaluation

def value(e, env):
    if e[0] == "v":
        return env[e[1]]
    if e[0] == "c":
        return e[1]
    return call(e[1], e[2], [value(a, env) for a in e[3]])


def known(e, env):
    return e[0] != "_" and all(n in env for n in names_of(e))


def names_of(e):
    out = []
    names(e, out)
    return out


def match(row, args, env):
    new = env
    late = []
    for v, a in zip(row, args):
        if a[0] == "_":
            continue
        if a[0] == "v":
            if a[1] in new:
                if new[a[1]] != v:
                    return None
            else:
                if new is env:
                    new = dict(env)
                new[a[1]] = v
        else:
            late.append((v, a))
    for v, a in late:
        try:
            if value(a, new) != v:
                return None
        except Fail:
            return None
    return new


# How ready a literal is, the least first; None: not yet.
def ready(l, env, outer):
    k = l[0]
    if k == "atom":
        plain = [a for a in l[2] if a[0] == "v"]
        got = set(env) | {a[1] for a in plain}
        return 3 if all(n in got for a in l[2] if a[0] == "f" for n in names_of(a)) else None
    if k == "not":
        return 1 if all(a[0] == "_" or known(a, env) for a in l[2]) else None
    if k == "contains":
        return 1 if known(l[1], env) and known(l[2], env) else None
    if k == "cmp":
        a, b = known(l[2], env), known(l[3], env)
        if a and b:
            return 0
        if l[1] == "=" and ((a and l[3][0] == "v") or (b and l[2][0] == "v")):
            return 0
        return None
    if k == "range":
        return 2 if known(l[2], env) and known(l[3], env) else None
    if k == "agg":
        return 4 if all(n in env for n in l[6]) else None
    return 5 if all(n in env for n in l[2]) else None


def solve(body, env, db):
    if not body:
        yield env
        return
    best, at = None, None
    for i, l in enumerate(body):
        r = ready(l, env, None)
        if r is not None and (best is None or r < best):
            best, at = r, i
    if best is None:
        raise AssertionError("nothing is ready: " + show_body(body))
    l, rest = body[at], body[:at] + body[at + 1:]
    k = l[0]
    if k == "atom":
        for row in db.like(l[1], l[2], env):
            e = match(row, l[2], env)
            if e is not None:
                yield from solve(rest, e, db)
        return
    if k == "or":
        for b in l[1]:
            for e in solve(b, env, db):
                yield from solve(rest, e, db)
        return
    try:
        if k == "not":
            if any(match(row, l[2], env) is not None for row in db.like(l[1], l[2], env)):
                return
            [value(a, env) for a in l[2] if a[0] != "_"]
        elif k == "contains":
            if value(l[1], env) not in value(l[2], env):
                return
        elif k == "cmp":
            if known(l[2], env) and known(l[3], env):
                if not compare(l[1], value(l[2], env), value(l[3], env)):
                    return
            else:
                var, e = (l[2], l[3]) if known(l[3], env) else (l[3], l[2])
                env = dict(env, **{var[1]: value(e, env)})
        elif k == "range":
            a, b = value(l[2], env), value(l[3], env)
            for x in range(a, b, 1 if a <= b else -1):
                if l[1] not in env or env[l[1]] == x:
                    yield from solve(rest, dict(env, **{l[1]: x}), db)
            return
        elif k == "agg":
            env = aggregate(l, env, db)
            if env is None:
                return
    except Fail:
        return
    yield from solve(rest, env, db)


def aggregate(l, env, db):
    _, var, fn, target, body, witnesses, outer = l
    inside = {n: env[n] for n in outer}
    found = []
    for e in solve(body, inside, db):
        if target is None:
            found.append((None, e))
            continue
        try:
            found.append((value(target, e), e))
        except Fail:
            pass
    vs = [v for v, _ in found]
    if fn == "count":
        r = len(found)
    elif fn == "sum":
        r = real(math.fsum(vs)) if target[2] == "float" else wrap(sum(vs))
    elif not vs:
        return None
    elif fn == "mean":
        r = real(math.fsum(vs) / len(vs))
    else:
        r = (min if fn == "min" else max)(vs, key=order)
    if var:
        if var in env and env[var] != r:
            return None
        env = dict(env, **{var: r})
    if witnesses:
        best = min(tuple(order(e[w]) for w in witnesses) for v, e in found if v == r)
        for w, b in zip(witnesses, best):
            env[w] = b.decode() if isinstance(b, bytes) else b
    return env


# Relations by name, sets that only grow, and their rows by some columns.
class Db(dict):
    def like(self, name, args, env):
        cols = tuple(i for i, a in enumerate(args) if a[0] == "c" or (a[0] == "v" and a[1] in env))
        rows = self[name]
        if not cols or len(rows) < 8:
            return list(rows)
        if not hasattr(self, "by"):
            self.by = {}
        size, by = self.by.get((name, cols), (-1, None))
        if size != len(rows):
            by = {}
            for row in rows:
                by.setdefault(tuple(row[i] for i in cols), []).append(row)
            self.by[name, cols] = len(rows), by
        return by.get(tuple(value(args[i], env) for i in cols), [])


def evaluate(p, tables):
    db = Db((r, set(rows)) for r, rows in tables.items())
    for r in p.rels:
        db.setdefault(r.name, set())
    for group in p.groups:
        rules = [r for r in p.rules if r[0] in group]
        new = True
        while new:
            new = False
            for head, args, body, _ in rules:
                got = set()
                for env in solve(body, {}, db):
                    try:
                        got.add(tuple(value(a, env) for a in args))
                    except Fail:
                        pass
                if not got <= db[head]:
                    db[head] |= got
                    new = True
            if sum(len(v) for v in db.values()) > 10000:
                raise TooMany
    return db


class TooMany(Exception):
    pass


# ---- programs

class Rel:
    def __init__(self, name, types, group):
        self.name, self.types, self.group = name, types, group


class Gen:
    def __init__(self, r):
        self.r = r
        self.numbers, self.most = r.choice([(4, 9)] * 8 + [(12, 40), (40, 150)])
        self.rels, self.rules, self.groups = [], [], []
        self.base = []
        for i in range(r.randint(2, 4)):
            self.base.append(Rel("t%d" % i, [self.type() for _ in range(r.randint(1, 3))], 0))
        self.rels += self.base
        n = 0
        for g in range(1, r.randint(2, 5)):
            group = []
            for _ in range(r.choice([1, 1, 1, 2, 3])):
                rel = Rel("r%d" % n, [self.type() for _ in range(r.randint(1, 3))], g)
                n += 1
                group.append(rel)
            self.rels += group
            self.groups.append({x.name for x in group})
            for rel in group:
                want = r.randint(1, 3)
                for _ in range(20):
                    if want == 0:
                        break
                    rule = self.rule(rel, group)
                    if rule:
                        self.rules.append(rule)
                        want -= 1

    def type(self):
        return self.r.choice(["number", "number", "number", "symbol", "symbol", "float"])

    def constant(self, t):
        r = self.r
        return ("c", r.randint(-1, self.numbers) if t == "number" else r.choice(WORDS) if t == "symbol" else r.choice(FLOATS), t)

    def var(self):
        self.n += 1
        return "v%d" % self.n

    def of(self, bound, t):
        return [v for v, vt in bound.items() if vt == t]

    # An atom over what is bound, and what it binds more.
    def atom(self, rel, bound, fresh=0.6):
        r = self.r
        args = []
        for t in rel.types:
            same = self.of(bound, t)
            c = r.random()
            if same and c > fresh:
                args.append(("v", r.choice(same), t))
            elif c < 0.07:
                args.append(self.constant(t))
            elif c < 0.17:
                args.append(("_",))
            elif c < 0.21 and same and t == "number":
                args.append(self.expr(t, bound))
            else:
                v = self.var()
                bound[v] = t
                args.append(("v", v, t))
        return ("atom", rel.name, args)

    def expr(self, t, bound, depth=1):
        r = self.r
        same = self.of(bound, t)
        if not same or r.random() < 0.15:
            return self.constant(t)
        v = ("v", r.choice(same), t)
        if r.random() < 0.4:
            return v
        more = self.expr(t, bound, depth - 1) if depth > 0 else self.constant(t)
        if t == "number":
            syms = self.of(bound, "symbol")
            if syms and r.random() < 0.15:
                s = ("v", r.choice(syms), "symbol")
                return ("f", r.choice(["strlen", "to_number"]), t, [s])
            fn = r.choice(["+", "-", "*", "/", "%", "max", "min", "neg", "bxor", "band"])
            return ("f", fn, t, [v] if fn == "neg" else [v, more])
        if t == "float":
            nums = self.of(bound, "number")
            if nums and r.random() < 0.2:
                return ("f", "to_float", t, [("v", r.choice(nums), "number")])
            fn = r.choice(["+", "-", "*", "neg", "max", "min"])
            return ("f", fn, t, [v] if fn == "neg" else [v, more])
        nums = self.of(bound, "number")
        if nums and r.random() < 0.3:
            return ("f", "to_string", t, [("v", r.choice(nums), "number")])
        if r.random() < 0.3:
            return ("f", "substr", t, [v, ("c", r.randint(0, 2), "number"), ("c", r.randint(0, 2), "number")])
        return ("f", r.choice(["cat", "cat", "max", "min"]), t, [v, more])

    def condition(self, bound):
        r = self.r
        if not bound:
            return None
        v = r.choice(list(bound))
        t = bound[v]
        if t == "symbol" and r.random() < 0.2:
            return ("contains", ("c", r.choice(["a", "b", "", "1"]), t), ("v", v, t))
        op = r.choice(["<", "<=", ">", ">=", "!=", "!=", "="])
        a, b = ("v", v, t), self.expr(t, bound)
        return ("cmp", op, a, b) if r.random() < 0.7 else ("cmp", op, b, a)

    def aggregate(self, lower, bound, head, depth=1):
        r = self.r
        inside = {v: t for v, t in bound.items() if r.random() < 0.5}
        outer = set(inside)
        body = [self.atom(r.choice(lower), inside, 0.5)]
        if r.random() < 0.3:
            body.append(self.atom(r.choice(lower), inside, 0.4))
        if r.random() < 0.3:
            c = self.condition(inside)
            if c:
                body.append(c)
        if r.random() < 0.15:
            rel = r.choice(lower)
            body.append(self.negation(rel, inside))
        if depth > 0 and r.random() < 0.15:
            body.append(self.aggregate(lower, inside, None, depth - 1))
        local = [v for v in inside if v not in outer]
        fn = r.choice(["count", "sum", "min", "max", "mean"])
        used = [v for v in names_in(body, []) if v in outer]
        target = None
        if fn != "count":
            ts = [t for t in (["number", "float", "symbol"] if fn in ("min", "max") else ["number", "float"]) if self.of(inside, t)]
            if not ts:
                fn = "count"
            else:
                t = r.choice(ts)
                target = self.expr(t, inside) if r.random() < 0.3 else ("v", r.choice(self.of(inside, t)), t)
                if not any(n in local for n in names_of(target)):
                    target, fn = None, "count"
        if target:
            used += [n for n in names_of(target) if n in outer and n not in used]
        v = self.var()
        witnesses = []
        if fn in ("min", "max") and head is not None and r.random() < 0.4:
            # What the head takes from the row: an argument of an atom of this body.
            plain = [a[1] for l in body if l[0] == "atom" for a in l[2] if a[0] == "v" and a[1] in local]
            witnesses = list(dict.fromkeys(r.choice(plain) for _ in range(r.randint(1, 2)))) if plain else []
            for w in witnesses:
                head[w] = inside[w]
        bound[v] = "number" if fn == "count" else "float" if fn == "mean" else target[2]
        return ("agg", v, fn, target, body, witnesses, used)

    def negation(self, rel, bound):
        r = self.r
        args = []
        for t in rel.types:
            same = self.of(bound, t)
            args.append(("v", r.choice(same), t) if same and r.random() < 0.75 else self.constant(t) if r.random() < 0.2 else ("_",))
        return ("not", rel.name, args)

    def rule(self, head, group):
        r = self.r
        self.n = 0
        lower = [x for x in self.rels if x.group < head.group]
        bound, body = {}, []
        recursive = False
        for i in range(r.choice([1, 1, 2, 2, 3, 4])):
            rel = r.choice(lower if i == 0 or r.random() < 0.55 else group)
            recursive = recursive or rel.group == head.group
            body.append(self.atom(rel, bound))
        for _ in range(r.choice([0, 0, 1, 2])):
            c = self.condition(bound)
            if c:
                body.append(c)
        if r.random() < 0.3:
            body.append(self.negation(r.choice(lower), bound))
        if r.random() < 0.2:
            # Alternatives, each of what is bound: they bind nothing for the rest.
            alts, outer = [], []
            for _ in range(r.randint(2, 3)):
                inside = dict(bound)
                b = []
                for _ in range(r.randint(1, 2)):
                    l = self.atom(r.choice(lower), inside, 0.3) if r.random() < 0.6 else self.condition(inside)
                    if l:
                        b.append(l)
                if b:
                    alts.append(b)
                    outer += [n for n in names_in(b, []) if n in bound]
            if alts:
                body.append(("or", alts, outer))
        of_rows = {}
        if r.random() < 0.35:
            body.append(self.aggregate(lower, bound, of_rows))
        if not recursive and r.random() < 0.1:
            v = self.var()
            body.append(("range", v, self.constant("number"), self.expr("number", bound)))
            bound[v] = "number"
            # Not a long one.
            body.append(("cmp", "<", ("v", v, "number"), ("c", 9, "number")))
            body.append(("cmp", ">", ("v", v, "number"), ("c", -9, "number")))
            nums = [("c", r.randint(-2, 1), "number"), ("c", r.randint(0, 5), "number")]
            body[-3] = ("range", v, nums[0], nums[1])
        if not recursive and r.random() < 0.2:
            t = r.choice(["number", "symbol", "float"])
            v = self.var()
            e = self.expr(t, bound)
            body.append(("cmp", "=", ("v", v, t), e))
            bound[v] = t
        args = []
        # Witnesses are such by being read in the head, and nowhere else.
        bound.update(of_rows)
        must = list(of_rows)
        for t in head.types:
            wanted = [w for w in must if bound[w] == t]
            if wanted:
                must.remove(wanted[0])
                args.append(("v", wanted[0], t))
                continue
            same = self.of(bound, t)
            if recursive:
                if not same:
                    if r.random() < 0.7:
                        return None
                    args.append(self.constant(t))
                    continue
                v = ("v", r.choice(same), t)
                if t == "number" and v[1] not in of_rows and r.random() < 0.25:
                    # It ends: what it makes is small.
                    k = ("c", r.randint(1, 2), t)
                    body.append(("cmp", "<", v, ("c", r.randint(3, 8), t)))
                    body.append(("cmp", ">", v, ("c", -3, t)))
                    v = ("f", "+", t, [v, k])
                args.append(v)
            else:
                args.append(self.expr(t, bound))
        if must:
            return None
        if r.random() < 0.3:
            r.shuffle(body)
        # The witnesses in the order the rule writes its variables.
        first = []
        for a in args:
            names(a, first)
        names_in(body, first)
        body = [l if l[0] != "agg" else l[:5] + (sorted(l[5], key=first.index),) + l[6:] for l in body]
        return (head.name, args, body, None)

    def rows(self, rel):
        r = self.r
        return {tuple(self.constant(t)[1] for t in rel.types) for _ in range(r.randint(0, self.most))}

    def text(self):
        out = []
        for rel in self.rels:
            if rel.group:
                out.append(".decl %s(%s)" % (rel.name, ", ".join("a%d: %s" % (i, t) for i, t in enumerate(rel.types))))
        for head, args, body, _ in self.rules:
            out.append("%s(%s) :- %s." % (head, ", ".join(show(a) for a in args), show_body(body)))
        return "\n".join(out) + "\n"


# ---- the engines

def literal(v):
    if isinstance(v, str):
        return "'%s'" % v.replace("'", "''")
    return repr(v)


def cell(v):
    return v if isinstance(v, str) else repr(float(v)) if isinstance(v, float) else str(v)


def close(a, b):
    if a == b:
        return True
    return len(a) == len(b) and all(x == y or (isinstance(x, float) and abs(x - y) <= 1e-12 * max(abs(x), abs(y))) for x, y in zip(a, b))


def read(line, types):
    out = []
    parts = line.split("\x1f")
    if len(parts) != len(types):
        return ("?", line)
    for x, t in zip(parts, types):
        out.append(int(x) if t == "number" else real(float(x)) if t == "float" else x)
    return tuple(out)


def difference(want, got):
    want, got = sorted(want), sorted(got)
    if len(want) == len(got) and all(close(a, b) for a, b in zip(want, got)):
        return None
    miss = [x for x in want if x not in got][:4]
    more = [x for x in got if x not in want][:4]
    return "%d rows, %d wanted; not there %s; more %s" % (len(got), len(want), miss, more)


def one(seed, args):
    r = random.Random(seed)
    p = Gen(r)
    # A table may have a row more than once, a relation has it or not.
    tables = {t.name: collections.Counter(p.rows(t)) for t in p.base}
    for rows in tables.values():
        rows.update({x: r.randint(1, 2) for x in sorted(rows, key=str) if r.random() < 0.15})
    # These have a column that the program does not see.
    keyed = {t.name for t in p.base if r.random() < 0.5}
    problems = []
    script, checks = ["\\set VERBOSITY verbose", "SET statement_timeout = '20s';"], []

    def check(what, query, types, want):
        checks.append((what, types, want))
        script.append("\\echo @%d" % (len(checks) - 1))
        script.append(query + ";")

    def fill(name, rows):
        if rows:
            script.append("INSERT INTO %s(%s) VALUES %s;" % (name, ", ".join("c%d" % i for i in range(len(next(iter(rows))))), ", ".join("(%s)" % ", ".join(map(literal, x)) for x in sorted(rows.elements(), key=str))))

    try:
        db = evaluate(p, tables)
    except TooMany:
        return seed, None, ""
    for t in p.base:
        cols = ["c%d %s NOT NULL" % (i, SQL[x]) for i, x in enumerate(t.types)]
        if t.name in keyed:
            cols.insert(r.randint(0, len(cols)), "id bigint GENERATED ALWAYS AS IDENTITY" + r.choice(["", " PRIMARY KEY"]))
        script.append("CREATE TABLE %s(%s);" % (t.name, ", ".join(cols)))
        for i in range(len(t.types)):
            if r.random() < 0.3:
                script.append("CREATE INDEX ON %s(c%d);" % (t.name, i))
        fill(t.name, tables[t.name])
    derived = [x for x in p.rels if x.group]
    outputs = r.sample(derived, min(len(derived), 2)) + [derived[-1]]
    outputs = list({x.name: x for x in outputs}.values())
    source = "".join(".table %s(%s)\n" % (t.name, ", ".join("c%d" % i for i in range(len(t.types)))) for t in p.base) + p.text()
    for o in outputs:
        text = "$dl$%s.output %s\n$dl$" % (source, o.name)
        script.append("\\echo @made")
        script.append("CREATE VIEW v_%s AS DATALOG %s;" % (o.name, text))
        script.append("CREATE MATERIALIZED VIEW m_%s AS DATALOG %s;" % (o.name, text))
        script.append("CREATE MATERIALIZED VIEW i_%s WITH (incremental = true) AS DATALOG %s;" % (o.name, text))

    def compare_all(db, deep):
        for o in outputs:
            rows, types = db[o.name], o.types
            check("i_%s" % o.name, "TABLE i_%s" % o.name, types, rows)
            if not deep:
                continue
            check("v_%s" % o.name, "TABLE v_%s" % o.name, types, rows)
            for _ in range(4):
                cols = sorted(r.sample(range(len(types)), r.randint(1, len(types))))
                some = r.choice(sorted(rows, key=str)) if rows and r.random() < 0.8 else None
                key = {c: some[c] if some and r.random() < 0.9 else p.constant(types[c])[1] for c in cols}
                want = [x for x in rows if all(x[c] == k for c, k in key.items())]
                how = r.randrange(3)
                where = " AND ".join("a%d = %s" % (c, literal(k)) for c, k in key.items())
                if how == 0:
                    check("v_%s asked %s" % (o.name, where), "SELECT * FROM v_%s WHERE %s" % (o.name, where), types, want)
                    continue
                keys = {tuple(key.values())} | {tuple((r.choice(sorted(rows, key=str))[c] if rows and r.random() < 0.6 else p.constant(types[c])[1]) for c in cols) for _ in range(3)}
                values = "(VALUES %s) k(%s)" % (", ".join("(%s)" % ", ".join("%s::%s" % (literal(x), SQL[types[c]]) for x, c in zip(k, cols)) for k in sorted(keys, key=str)),
                                                ", ".join("k%d" % c for c in cols))
                on = " AND ".join("v.a%d = k.k%d" % (c, c) for c in cols)
                if how == 1:
                    want = [x for x in rows for k in keys if all(x[c] == y for c, y in zip(cols, k))]
                    check("v_%s joined on %s" % (o.name, cols), "SELECT v.* FROM %s JOIN v_%s v ON %s" % (values, o.name, on), types, want)
                else:
                    want = [k + (sum(all(x[c] == y for c, y in zip(cols, k)) for x in rows),) for k in keys]
                    check("v_%s counted by %s" % (o.name, cols), "SELECT k.*, (SELECT count(*) FROM v_%s v WHERE %s) FROM %s" % (o.name, on, values),
                          [types[c] for c in cols] + ["number"], want)

    compare_all(db, True)
    for step in range(r.randint(2, 5)):
        before = {k: v.copy() for k, v in tables.items()}
        back = r.random() < 0.3
        script.append("BEGIN;")
        for _ in range(r.randint(1, 3)):
            t = r.choice(p.base)
            there = tables[t.name]
            c = r.random()
            i = r.randrange(len(t.types))
            some = r.choice(sorted(there, key=str)) if there else None
            k = some[i] if some and r.random() < 0.6 else p.constant(t.types[i])[1]
            where = "c%d = %s" % (i, literal(k))
            if c < 0.45:
                rows = collections.Counter(tuple(p.constant(x)[1] for x in t.types) for _ in range(r.randint(1, 4)))
                if some and r.random() < 0.3:
                    rows[some] += 1
                fill(t.name, rows)
                there.update(rows)
            elif c < 0.65:
                script.append("DELETE FROM %s WHERE %s;" % (t.name, where))
                tables[t.name] = collections.Counter({x: n for x, n in there.items() if x[i] != k})
            elif c < 0.75 and t.name in keyed:
                # One of equal rows.
                script.append("DELETE FROM %s WHERE id = (SELECT min(id) FROM %s WHERE %s);" %
                              (t.name, t.name, " AND ".join("c%d = %s" % (j, literal(x)) for j, x in enumerate(some or [])) or "false"))
                if some:
                    there[some] -= 1
                    tables[t.name] = +there
            elif c < 0.92:
                j = r.randrange(len(t.types))
                to = p.constant(t.types[j])[1]
                script.append("UPDATE %s SET c%d = %s WHERE %s;" % (t.name, j, literal(to), where))
                rows = collections.Counter()
                for x, n in there.items():
                    rows[x[:j] + (to,) + x[j + 1:] if x[i] == k else x] += n
                tables[t.name] = rows
            else:
                script.append("TRUNCATE %s;" % t.name)
                tables[t.name] = collections.Counter()
        try:
            db = evaluate(p, tables)
        except TooMany:
            script.append("ROLLBACK;")
            break
        compare_all(db, False)
        script.append("ROLLBACK;" if back else "COMMIT;")
        if back:
            tables = before
            db = evaluate(p, tables)
            compare_all(db, False)
    else:
        db = evaluate(p, tables)
    compare_all(evaluate(p, tables), True)
    for o in outputs:
        script.append("REFRESH MATERIALIZED VIEW m_%s;" % o.name)
        check("m_%s" % o.name, "TABLE m_%s" % o.name, o.types, evaluate(p, tables)[o.name])

    # As a program of facts, in batch and as a machine.
    db = evaluate(p, tables)
    facts = "".join(".decl %s(%s)\n" % (t.name, ", ".join("c%d: %s" % (i, x) for i, x in enumerate(t.types))) +
                    "".join("%s(%s).\n" % (t.name, ", ".join(map(text_of, x))) for x in sorted(tables[t.name], key=str)) for t in p.base)
    program = facts + p.text()
    with tempfile.TemporaryDirectory() as d:
        env = dict(os.environ, TMPDIR=d)
        with open(d + "/s.sql", "w") as f:
            f.write("\n".join(script) + "\n")
        with open(d + "/p.dl", "w") as f:
            f.write(program + "".join(".output %s\n" % o.name for o in derived))
        with open(d + "/p.steps", "w") as f:
            f.write("@1\n" + "".join("? %s\n" % o.name for o in derived))
        os.mkdir(d + "/out")
        try:
            g = subprocess.run([args.msql, "-X", "-A", "-t", "-F", "\x1f", "-f", d + "/s.sql"], capture_output=True, text=True, timeout=300, env=env)
            if "take more than incremental_work_mem" in g.stderr:
                return seed, None, ""
            if g.returncode != 0:
                problems.append("msql: exit code %d" % g.returncode)
            for line in g.stderr.splitlines():
                if "ERROR" in line:
                    problems.append(line[:300])
            parts = {}
            at = None
            for line in g.stdout.splitlines():
                if line.startswith("@"):
                    at = line[1:]
                    parts.setdefault(at, [])
                elif at is not None and not line.split(" ")[0] in ("INSERT", "DELETE", "UPDATE", "BEGIN", "COMMIT", "ROLLBACK", "TRUNCATE", "REFRESH"):
                    parts[at].append(line)
            for i, (what, types, want) in enumerate(checks):
                d1 = difference(want, [read(x, types) for x in parts.get(str(i), [])])
                if d1:
                    problems.append("%s (check %d): %s" % (what, i, d1))
            g = subprocess.run([args.mdatalog, "p.dl", "-D", "out"], capture_output=True, text=True, timeout=100, env=env, cwd=d)
            if g.returncode != 0:
                problems.append("mdatalog: " + (g.stdout + g.stderr)[:300])
            else:
                for o in derived:
                    with open("%s/out/%s.csv" % (d, o.name)) as f:
                        got = [read(x.replace("\t", "\x1f"), o.types) for x in f.read().split("\n")[:-1]]
                    d1 = difference(db[o.name], got)
                    if d1:
                        problems.append("mdatalog %s: %s" % (o.name, d1))
            g = subprocess.run([args.mdatalog, "p.dl", "--steps", "p.steps"], capture_output=True, text=True, timeout=100, env=env, cwd=d)
            if g.returncode != 0:
                problems.append("the machine: " + (g.stdout + g.stderr)[:300])
            else:
                got, at = {}, None
                for line in g.stdout.splitlines():
                    if line.startswith("  ") and at:
                        got[at] += 1
                    elif line in {o.name for o in derived}:
                        at = line
                        got[at] = 0
                    else:
                        at = None
                        if line.startswith("refused"):
                            problems.append("the machine: " + line[:300])
                for o in derived:
                    if got.get(o.name) != len(db[o.name]):
                        problems.append("the machine's %s: %s rows, %d wanted" % (o.name, got.get(o.name), len(db[o.name])))
        except subprocess.TimeoutExpired as e:
            said = e.stdout or b""
            said = said if isinstance(said, str) else said.decode(errors="replace")
            problems.append("does not end: %s; the last it said:\n%s" % (" ".join(e.cmd)[:200], said[-400:]))
        if problems and args.keep:
            os.makedirs(args.keep, exist_ok=True)
            for name, t in (("sql", "\n".join(script)), ("dl", program), ("txt", "\n".join(problems))):
                with open("%s/%d.%s" % (args.keep, seed, name), "w") as f:
                    f.write(t + "\n")
    return seed, problems, source


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--msql", required=True)
    ap.add_argument("--mdatalog", required=True)
    ap.add_argument("--seeds", default="1:60")
    ap.add_argument("--jobs", type=int, default=8)
    ap.add_argument("--keep")
    args = ap.parse_args()
    args.msql, args.mdatalog = os.path.abspath(args.msql), os.path.abspath(args.mdatalog)
    a, b = map(int, args.seeds.split(":"))
    bad = left = 0
    with concurrent.futures.ProcessPoolExecutor(args.jobs) as pool:
        for seed, problems, source in pool.map(one, range(a, b + 1), [args] * (b + 1 - a)):
            if problems is None:
                left += 1
            elif problems:
                bad += 1
                print("seed %d\n  %s\n%s" % (seed, "\n  ".join(problems[:8]), source), flush=True)
    print("%d programs, %d too large, %d with a difference" % (b + 1 - a, left, bad))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
