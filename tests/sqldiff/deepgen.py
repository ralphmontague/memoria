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

# Series 14, R9 (docs/datalog-views-review.md): random queries of other shapes than
# sqldiff.py's: subqueries correlated at any depth, WITH and WITH RECURSIVE inside them,
# LATERAL items, functions in FROM and in the select list, USING, whole rows, windows
# over groups, DISTINCT ON. `sqldiff.py --deep` and `waysdiff.py --deep` run them.
#
#   deepgen.py SEED     # its tables and twenty queries

import random

TABLES = {
    "t0": [("k", "int4"), ("a", "int4"), ("b", "int8"), ("s", "text"), ("n", "numeric"), ("d", "date"), ("f", "bool")],
    "t1": [("k", "int4"), ("a", "int4"), ("s", "text"), ("n", "numeric"), ("arr", "int4[]"), ("ts", "timestamp")],
    "t2": [("k", "int4"), ("p", "int4"), ("s", "text"), ("j", "jsonb"), ("x", "float8")],
}
DDL = [
    "CREATE TABLE t0(k int PRIMARY KEY, a int, b int8, s text, n numeric, d date, f bool)",
    "CREATE TABLE t1(k int PRIMARY KEY, a int, s text, n numeric, arr int[], ts timestamp)",
    "CREATE TABLE t2(k int PRIMARY KEY, p int, s text, j jsonb, x float8)",
]
LITERALS = {
    "int4": ["0", "1", "2", "3", "4", "5", "7", "-1"],
    "int8": ["0::int8", "1::int8", "2::int8", "3::int8", "5::int8", "'-4'::int8"],
    "text": ["%s::text" % s for s in ("''", "'a'", "'b'", "'ab'", "'B'", "'10'")],
    "numeric": ["0::numeric", "1.5::numeric", "2::numeric", "'-0.5'::numeric", "3::numeric"],
    "date": ["date '2020-01-01'", "date '2020-01-02'", "date '2021-03-04'"],
    "bool": ["true", "false"],
    "int4[]": ["'{1,2}'::int4[]", "'{}'::int4[]", "'{3,NULL,1}'::int4[]"],
    "timestamp": ["timestamp '2020-01-01 10:00:00'", "timestamp '2020-01-02 00:00:00'"],
    "jsonb": ["'{\"a\": 1, \"b\": [1,2]}'::jsonb", "'[1, 2, 3]'::jsonb", "'{\"a\": \"x\"}'::jsonb", "'3'::jsonb"],
    "float8": ["0::float8", "1.5::float8", "2::float8", "'-0.5'::float8"],
}
TYPES = ["int4", "int8", "text", "numeric", "date", "bool", "float8", "int4", "text", "int4[]"]


class Schema:
    tables = list(TABLES.items())


def names(prefix, n):
    return ", ".join("%s%d" % (prefix, i) for i in range(n))


class Gen:
    """setup(): statements; query(): (the query, whether its order is total, None). A
    `scopes` is the levels a place sees, the innermost last: lists of (column, type)."""

    def __init__(self, seed):
        self.rnd = random.Random(seed)
        self.schema = Schema
        self.n = 0

    def setup(self):
        out = list(DDL)
        for t, cols in TABLES.items():
            rows = []
            for i in range(self.rnd.choice([0, 3, 9, 14])):
                vals = [str(i + 1) if c == "k" else "NULL" if self.rnd.random() < 0.15 else self.literal(ty) for c, ty in cols]
                rows.append("(%s)" % ", ".join(vals))
            if rows:
                out.append("INSERT INTO %s VALUES %s" % (t, ", ".join(rows)))
        return [s + ";" for s in out]

    def literal(self, ty):
        return self.rnd.choice(LITERALS[ty])

    def alias(self, prefix="q"):
        self.n += 1
        return "%s%d" % (prefix, self.n)

    # ---- expressions

    def column(self, scopes, ty, far=0.25):
        levels = [[c for c, t in s if t == ty] for s in scopes]
        levels = [s for s in levels if s]
        if not levels:
            return None
        near = self.rnd.random() > far or len(levels) == 1
        return self.rnd.choice(levels[-1] if near else self.rnd.choice(levels))

    def expr(self, scopes, ty, d=0):
        r = self.rnd
        col = self.column(scopes, ty)
        if d >= 3 or r.random() < 0.4:
            return col if col and r.random() < 0.85 else self.literal(ty)

        def e(t):
            return self.expr(scopes, t, d + 1)
        k = r.random()
        if k < 0.08:
            return "coalesce(%s, %s)" % (e(ty), e(ty))
        if k < 0.16:
            return "CASE WHEN %s THEN %s ELSE %s END" % (self.pred(scopes, d + 1), e(ty), e(ty))
        if k < 0.20:
            return "nullif(%s, %s)" % (e(ty), e(ty))
        if k < 0.34 and d < 2:
            return self.scalar(scopes, ty, d)
        if ty == "int4":
            return r.choice([lambda: "(%s + %s)" % (e("int4"), e("int4")), lambda: "length(%s)" % e("text"),
                             lambda: "(%s)::int4" % e("int8"), lambda: "cardinality(%s)" % e("int4[]"),
                             lambda: "(%s - %s)" % (e("date"), e("date")), lambda: "(%s)[%d]" % (e("int4[]"), r.randint(0, 3)),
                             lambda: "extract(day FROM %s)::int4" % e("date"), lambda: "(%s)::int4" % e("bool")])()
        if ty == "int8":
            return r.choice([lambda: "(%s * %s)" % (e("int8"), e("int4")), lambda: "(%s)::int8" % e("int4"), lambda: "abs(%s)" % e("int8")])()
        if ty == "text":
            return r.choice([lambda: "(%s || %s)" % (e("text"), e("text")), lambda: "upper(%s)" % e("text"),
                             lambda: "(%s)::text" % e(r.choice(["int4", "int8", "date", "bool"])),
                             lambda: "substr(%s, %d)" % (e("text"), r.randint(0, 2)),
                             lambda: "concat(%s, '-', %s)" % (e("text"), e("int4")), lambda: "array_to_string(%s, ',')" % e("int4[]")])()
        if ty == "numeric":
            return r.choice([lambda: "(%s + %s)" % (e("numeric"), e("int4")), lambda: "round(%s, 1)" % e("numeric"),
                             lambda: "greatest(%s, %s)" % (e("numeric"), e("numeric")), lambda: "(%s)::numeric" % e("int8")])()
        if ty == "date":
            return r.choice([lambda: "(%s + %d)" % (e("date"), r.randint(0, 2)), lambda: "least(%s, %s)" % (e("date"), e("date"))])()
        if ty == "bool":
            return self.pred(scopes, d + 1)
        if ty == "float8":
            return r.choice([lambda: "(%s * 2)" % e("float8"), lambda: "(%s)::float8" % e("int4")])()
        if ty == "int4[]":
            if d < 2 and r.random() < 0.25:
                return "ARRAY(SELECT z1 FROM (%s) z(z1) ORDER BY z1)" % self.select(scopes, ["int4"], d + 1)
            return r.choice([lambda: "(%s || %s)" % (e("int4[]"), e("int4")), lambda: "ARRAY[%s, %s]" % (e("int4"), e("int4")),
                             lambda: "array_append(%s, %s)" % (e("int4[]"), e("int4"))])()
        return "(%s)::timestamp" % e("date") if ty == "timestamp" else "to_jsonb(%s)" % e("int4")

    def pred(self, scopes, d=0):
        r = self.rnd
        ty = r.choice(["int4", "int4", "int8", "text", "numeric", "date", "float8"])

        def e(t):
            return self.expr(scopes, t, d + 1)
        k = r.random()
        if d >= 3 or k < 0.30:
            return "%s %s %s" % (e(ty), r.choice(["=", "<", ">", "<=", ">=", "<>"]), e(ty))
        if k < 0.36:
            return "%s IS %sNULL" % (e(ty), r.choice(["", "NOT "]))
        if k < 0.46:
            return "(%s %s %s)" % (self.pred(scopes, d + 1), r.choice(["AND", "OR"]), self.pred(scopes, d + 1))
        if k < 0.50:
            return "NOT (%s)" % self.pred(scopes, d + 1)
        if k < 0.54:
            return self.column(scopes, "bool") or "true"
        if k < 0.60:
            return "%s IS DISTINCT FROM %s" % (e(ty), e(ty))
        if k < 0.64:
            return "%s = ANY (%s)" % (e("int4"), e("int4[]"))
        if k < 0.68:
            return "(%s, %s) %s (%s, %s)" % (e("int4"), e("text"), r.choice(["=", "<", ">=", "IS DISTINCT FROM"]), e("int4"), e("text"))
        if d >= 2:
            return "%s IN (%s, %s)" % (e(ty), e(ty), e(ty))
        no = r.choice(["", "NOT "])
        if k < 0.78:
            return "%sEXISTS (%s)" % (no, self.select(scopes, [r.choice(TYPES)], d + 1))
        if k < 0.88:
            return "%s %sIN (%s)" % (e(ty), no, self.select(scopes, [ty], d + 1))
        if k < 0.93:
            return "%s %s %s (%s)" % (e(ty), r.choice(["=", "<", ">", "<>"]), r.choice(["ANY", "ALL"]), self.select(scopes, [ty], d + 1))
        if k < 0.96:
            return "(%s, %s) %sIN (%s)" % (e("int4"), e("text"), no, self.select(scopes, ["int4", "text"], d + 1))
        return "%s IN (VALUES (%s), (%s))" % (e("int4"), e("int4"), e("int4"))

    def scalar(self, scopes, ty, d):
        """A subquery of at most a row."""
        r = self.rnd
        if r.random() < 0.7:
            frm, own = self.from_clause(scopes, d + 1)
            inner = scopes + [own]
            aggs = {"int8": ["count(*)", "count(DISTINCT %s)" % self.expr(inner, "int4", 2)],
                    "bool": ["bool_or(%s)" % self.pred(inner, 2)],
                    "int4[]": ["array_agg(1)"]}.get(ty) or ["max(%s)" % self.expr(inner, ty, 2), "min(%s)" % self.expr(inner, ty, 2)]
            if ty == "numeric":
                aggs.append("sum(%s)" % self.expr(inner, ty, 2))
            return "(SELECT %s FROM %s%s)" % (r.choice(aggs), frm, self.where(inner, d + 1))
        t, a = r.choice(list(TABLES)), self.alias()
        own = [("%s.%s" % (a, c), ty2) for c, ty2 in TABLES[t]]
        return "(SELECT %s FROM %s %s WHERE %s.k = %s)" % (self.expr(scopes + [own], ty, d + 2), t, a, a, self.expr(scopes, "int4", 2))

    def where(self, scopes, d):
        return " WHERE " + self.pred(scopes, d) if self.rnd.random() < 0.75 else ""

    # ---- queries

    def from_item(self, scopes, before, d):
        """(the item, its columns, whether it may read the items before it)"""
        r = self.rnd
        k = r.random()
        a = self.alias()

        def types(n):
            return [r.choice(TYPES) for _ in range(r.randint(1, n))]

        def columns(tys):
            return [("%s.c%d" % (a, i), ty) for i, ty in enumerate(tys)]
        if k < 0.55 or d > 2:
            t = r.choice(list(TABLES))
            return "%s %s" % (t, a), [("%s.%s" % (a, c), ty) for c, ty in TABLES[t]], False
        if k < 0.70:
            tys = types(3)
            return "(%s) %s(%s)" % (self.select(scopes, tys, d + 1), a, names("c", len(tys))), columns(tys), False
        inner = scopes + [before]
        if k < 0.82:
            tys = types(2)
            return "LATERAL (%s) %s(%s)" % (self.select(inner, tys, d + 1), a, names("c", len(tys))), columns(tys), True
        if k < 0.88:
            return "generate_series(1, least(%s, 4)) %s(g)" % (self.expr(inner, "int4", 2), a), [(a + ".g", "int4")], True
        if k < 0.94:
            return "unnest(%s) WITH ORDINALITY %s(u, o)" % (self.expr(inner, "int4[]", 2), a), [(a + ".u", "int4"), (a + ".o", "int8")], True
        rows = ", ".join("(%s, %s)" % (self.literal("int4"), self.literal("text")) for _ in range(2))
        return "(VALUES %s) %s(v, w)" % (rows, a), [(a + ".v", "int4"), (a + ".w", "text")], False

    def from_clause(self, scopes, d):
        r = self.rnd
        out, cols = "", []
        for i in range(1 if d > 1 else r.choice([1, 1, 2, 2, 3])):
            item, mine, lateral = self.from_item(scopes, cols, d)
            if not i:
                out = item
            else:
                join = r.choice(["JOIN", "LEFT JOIN", "JOIN", "CROSS JOIN", ","] if lateral else
                                ["JOIN", "LEFT JOIN", "RIGHT JOIN", "FULL JOIN", "CROSS JOIN", ","])
                if join in (",", "CROSS JOIN"):
                    out += (", " if join == "," else " CROSS JOIN ") + item
                else:
                    pairs = [(x, y) for x, t in cols for y, u in mine if t == u and t != "jsonb"]
                    if pairs and (join == "FULL JOIN" or r.random() < 0.7):
                        on = "%s = %s" % r.choice(pairs)
                    else:
                        # An ON sees its join's sides: PostgreSQL's 42P01 of an item before a comma is an error of both.
                        on = "true" if join == "FULL JOIN" else self.pred(scopes + [cols + mine], 2)
                    out += " %s %s ON %s" % (join, item, on)
            cols = cols + mine
        return out, cols

    def select(self, scopes, tys, d=0):
        r = self.rnd
        k = r.random()

        def items(at, depth):
            return ", ".join(self.expr(at, t, depth) for t in tys)
        if d < 3 and k < 0.10:
            op = r.choice(["UNION", "UNION ALL", "INTERSECT", "EXCEPT", "EXCEPT ALL"])
            return "(%s) %s (%s)" % (self.select(scopes, tys, d + 1), op, self.select(scopes, tys, d + 1))
        if k < 0.14:
            return "VALUES (%s), (%s)" % (items(scopes, 2), items(scopes, 2))
        frm, own = self.from_clause(scopes, d)
        inner = scopes + [own]
        if k < 0.34:
            return self.grouped(scopes, inner, own, frm, tys, d)
        if k < 0.40:
            w = self.alias("w")
            by = r.choice([c for c, t in own if t in ("int4", "text", "int8", "date")] or ["1"])
            fn = r.choice(["rank() OVER (ORDER BY %s)" % by, "dense_rank() OVER w", "count(*) OVER w", "max(%s) OVER w" % by,
                           "count(*) FILTER (WHERE %s) OVER w" % self.pred(inner, 2)])
            window = " WINDOW w AS (PARTITION BY %s ORDER BY %s)" % (self.expr(inner, "int4", 2), by) if fn.endswith(" w") else ""
            cs = names("c", len(tys))
            return "SELECT %s FROM (SELECT %s, %s FROM %s%s%s) %s(%s, r) WHERE r IS NOT NULL" % (
                cs, items(inner, 2), fn, frm, self.where(inner, d), window, w, cs)
        if k < 0.46 and d < 2:
            c, o = self.alias("c"), self.alias("o")
            two = [r.choice(TYPES) for _ in range(2)]
            own = [("%s.x%d" % (a, i), t) for a in (c, o) for i, t in enumerate(two)]
            return "WITH %s(x0, x1) AS %s(%s) SELECT %s FROM %s, %s %s%s" % (
                c, r.choice(["", "MATERIALIZED ", "NOT MATERIALIZED "]), self.select(scopes, two, d + 1),
                items(scopes + [own], 2), c, c, o, self.where(scopes + [own], 2))
        if k < 0.50 and d < 2:
            c = self.alias("r")
            own = [(c + ".i", "int4"), (c + ".t", "text")]
            return "WITH RECURSIVE %s(i, t) AS (SELECT 1, %s UNION%s SELECT %s.i + 1, %s FROM %s WHERE %s.i < %d) SELECT %s FROM %s%s" % (
                c, self.expr(scopes, "text", 2), r.choice(["", " ALL"]), c, self.expr(scopes + [own], "text", 2), c, c, r.randint(2, 4),
                items(scopes + [own], 2), c, self.where(scopes + [own], 2))
        return "SELECT %s%s FROM %s%s" % ("DISTINCT " if r.random() < 0.12 else "", items(inner, d + 1), frm, self.where(inner, d))

    def grouped(self, scopes, inner, own, frm, tys, d):
        r = self.rnd
        ty = r.choice(["int4", "text", "date", "bool"])
        key = self.expr(inner, ty, 2)
        if not any(c in key for c, _ in own):
            key = self.column([own], ty) or key
        if not any(c in key for c, _ in own):
            return "SELECT %s FROM %s%s" % (", ".join(self.expr(inner, t, d + 1) for t in tys), frm, self.where(inner, d))
        g = self.alias("g")
        cols = [(g + ".g", ty), (g + ".n", "int8"), (g + ".m", "int4"), (g + ".t", "text")]
        window = ""
        if r.random() < 0.4:
            window = ", sum(count(*)) OVER (ORDER BY %s) AS w" % key
            cols.append((g + ".w", "numeric"))
        having = " HAVING count(*) > %d" % r.randint(0, 2) if r.random() < 0.4 else ""
        # By its number when it has a subquery: two subqueries are two expressions.
        by = "1" if "SELECT" in key or r.random() < 0.5 else key
        q = "SELECT %s AS g, count(*) AS n, max(%s) AS m, min(%s) AS t%s FROM %s%s GROUP BY %s%s" % (
            key, self.expr(inner, "int4", 2), self.expr(inner, "text", 2), window if "SELECT" not in key else "", frm, self.where(inner, d), by, having)
        if "SELECT" in key:
            cols = cols[:4]
        return "SELECT %s FROM (%s) %s" % (", ".join(self.expr(scopes + [cols], t, 2) for t in tys), q, g)

    def query(self):
        r = self.rnd
        self.n = 0
        tys = [r.choice(TYPES) for _ in range(r.randint(1, 3))]
        k = r.random()
        if k < 0.12:
            keys = ", ".join("%d%s" % (i + 1, r.choice(["", " DESC", " NULLS FIRST"])) for i in range(len(tys)))
            return ("SELECT * FROM (%s) z(%s) ORDER BY %s LIMIT %d OFFSET %d" %
                    (self.select([], tys), names("c", len(tys)), keys, r.randint(1, 6), r.randint(0, 2)), True, None)
        if k < 0.18:
            cs = names("c", len(tys))
            return ("SELECT DISTINCT ON (c0) %s FROM (%s) z(%s) ORDER BY %s" %
                    (cs, self.select([], tys), cs, ", ".join(str(i + 1) for i in range(len(tys)))), False, None)
        if k < 0.26:
            t, u = r.sample(list(TABLES), 2)
            c = r.choice([c for c, ty in TABLES[t] if (c, ty) in TABLES[u]])
            own = [("x.k", "int4"), ("y.k", "int4"), ("x.s", "text"), ("y.s", "text"), (c, dict(TABLES[t])[c])]
            if c in ("k", "s"):
                own = [x for x in own if not x[0].endswith("." + c)]
            return ("SELECT %s, %s FROM %s x %s %s y USING (%s) WHERE %s" %
                    (c, self.expr([own], "text", 2), t, r.choice(["JOIN", "LEFT JOIN", "RIGHT JOIN", "FULL JOIN"]), u, c, self.pred([own], 1)), False, None)
        if k < 0.32:
            t = r.choice(list(TABLES))
            own = [("x." + c, ty) for c, ty in TABLES[t]]
            row = r.choice(["x", "row_to_json(x)", "to_jsonb(x)", "x IS NULL", "(x).k", "count(x) OVER ()"])
            return "SELECT x.k, %s, %s FROM %s x WHERE %s" % (row, self.expr([own], "text", 1), t, self.pred([own], 1)), False, None
        if k < 0.38:
            frm, own = self.from_clause([], 0)
            srf = r.choice(["generate_series(1, 2)", "unnest(%s)" % self.expr([own], "int4[]", 1)])
            return "SELECT %s, %s FROM %s%s" % (self.expr([own], "int4", 1), srf, frm, self.where([own], 1)), False, None
        return self.select([], tys), False, None


if __name__ == "__main__":
    import sys
    g = Gen(int(sys.argv[1]))
    print("\n".join(g.setup()))
    for _ in range(20):
        print(g.query()[0] + ";")


class Dml(Gen):
    """query(): a transaction, rolled back: INSERT, UPDATE, DELETE and MERGE with the
    queries above in every place, then the tables' rows. The tables of some seeds have no
    unique key."""

    def setup(self):
        out = super().setup()
        if self.rnd.random() < 0.3:
            out = [s.replace(" PRIMARY KEY", "") for s in out]
        return out

    def sets(self, scope, cols, several=0.3):
        r = self.rnd
        cs = r.sample(cols[1:], r.randint(1, 2))
        if len(cs) == 2 and r.random() < several:
            return "(%s) = (SELECT %s)" % (", ".join(c for c, _ in cs), ", ".join(self.expr(scope, ty, 1) for _, ty in cs))
        return ", ".join("%s = %s" % (c, self.expr(scope, ty) if r.random() < 0.9 else "DEFAULT") for c, ty in cs)

    def returning(self, scope, whole=("z", "z.*", "*", "(SELECT z)")):
        r = self.rnd
        if r.random() < 0.5:
            return ""
        items = ["z.k"] + [self.expr(scope, r.choice(TYPES), 1) for _ in range(r.randint(0, 2))]
        return " RETURNING " + ", ".join(items + ([r.choice(whole)] if r.random() < 0.4 else []))

    def merge(self, t, cols, own):
        r = self.rnd
        u = r.choice(list(TABLES))
        src = [("y." + c, ty) for c, ty in TABLES[u]]
        both, whens, last = [own + src], [], set()
        several = 0.3   # once: PostgreSQL 19 mixes up the values of two actions' SET (a, b) = (SELECT ..)
        for _ in range(r.randint(1, 3)):
            kind = r.choice(["MATCHED", "MATCHED", "NOT MATCHED", "NOT MATCHED BY SOURCE"])
            if kind in last:
                continue   # nothing reaches it: an error
            scope = both if kind == "MATCHED" else [src] if kind == "NOT MATCHED" else [own]
            cond = "" if r.random() < 0.4 else " AND " + self.pred(scope, 1)
            if not cond:
                last.add(kind)
            if kind == "NOT MATCHED":
                act = r.choice(["DO NOTHING", "INSERT (k, %s) VALUES (y.k + 1000, %s)" % (cols[1][0], self.expr(scope, cols[1][1], 1))])
            else:
                sets = self.sets(scope, cols, several)
                act = r.choice(["DELETE", "DO NOTHING", "UPDATE SET " + sets, "UPDATE SET " + sets])
                several = several if "(SELECT" not in act or not act.startswith("UPDATE SET (") else 0
            whens.append("WHEN %s%s THEN %s" % (kind, cond, act))
        whole = ("y", "z", "y.*", "*", "(SELECT y)", "merge_action()", "(y).k", "merge_action() || (SELECT z)::text")
        return "MERGE INTO %s z USING %s y ON z.k = y.k + %d %s%s" % (t, u, r.randint(0, 2), " ".join(whens), self.returning(both, whole))

    def rows_for(self, t, cols):
        n = len(cols) - 1
        order = ", ".join("c%d::text" % i if ty == "jsonb" else "c%d" % i for i, (_, ty) in enumerate(cols[1:]))
        return "SELECT row_number() OVER (ORDER BY %s) + (SELECT coalesce(max(k), 0) FROM %s), %s FROM (%s) q0(%s)" % (
            order, t, names("c", n), self.select([], [ty for _, ty in cols[1:]], 1), names("c", n))

    def change(self, t):
        r = self.rnd
        self.n = 0
        cols = TABLES[t]
        own = [("z." + c, ty) for c, ty in cols]
        k = r.random()
        if k < 0.25:
            return "UPDATE %s z SET %s%s%s" % (t, self.sets([own], cols), self.where([own], 0), self.returning([own]))
        if k < 0.40:
            # A source of one row: of several that a row joins, either may be taken.
            src = "(SELECT * FROM (%s) q0(y1, y2) ORDER BY 1, 2 LIMIT 1) y" % self.select([], ["int4", "text"], 1)
            q = r.choice(["y.", "y.", ""])
            scope = [own + [(q + "y1", "int4"), (q + "y2", "text")]]
            return "UPDATE %s z SET %s FROM %s%s%s" % (t, self.sets(scope, cols), src, self.where(scope, 0), self.returning(
                scope, ("y", "z", "y.*", "*", "(SELECT y)", "row_to_json(y)", "(z).*")))
        if k < 0.52:
            return "DELETE FROM %s z%s%s" % (t, self.where([own], 0), self.returning([own]))
        if k < 0.60:
            frm, more = self.from_clause([], 1)
            return "DELETE FROM %s z USING %s%s" % (t, frm, self.where([own + more], 0))
        if k < 0.78:
            return "INSERT INTO %s AS z %s%s" % (t, self.rows_for(t, cols), self.returning([own]))
        if k < 0.87:
            rows = "SELECT DISTINCT ON (k) k + %d, %s FROM %s ORDER BY k" % (r.randint(0, 3), ", ".join(c for c, _ in cols[1:]), t)
            scope = [own + [("excluded." + c, ty) for c, ty in cols]]
            act = "NOTHING" if r.random() < 0.3 else "UPDATE SET %s%s" % (self.sets(scope, cols), self.where(scope, 1))
            return "INSERT INTO %s AS z %s ON CONFLICT (k) DO %s%s" % (t, rows, act, self.returning([own]))
        return self.merge(t, cols, own)

    def query(self):
        r = self.rnd
        t = r.choice(list(TABLES))
        text = self.change(t)
        if r.random() < 0.12:
            # Another table's: which of two parts of a statement changes a row is not told.
            u = r.choice([x for x in TABLES if x != t])
            self.n = 500
            first = r.choice(["DELETE FROM %s z%s" % (u, self.where([[("z." + c, ty) for c, ty in TABLES[u]]], 1)),
                              "UPDATE %s z SET k = k + 2000" % u, "INSERT INTO %s (k) SELECT max(k) + 3000 FROM %s" % (u, u)])
            text = "WITH w0 AS (%s%s) %s" % (first, r.choice(["", " RETURNING *"]), text)
        rows = "; ".join("SELECT '%s', * FROM %s" % (t, t) for t in TABLES)
        return "BEGIN; %s; %s; ROLLBACK" % (text.replace("--", "- -"), rows), False, None
