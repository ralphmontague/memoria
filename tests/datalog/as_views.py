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

# Law V1 (docs/sql-datalog-views-design.md, 7) on Soufflé's corpus: a program as an SQL view
# gives what deem gives. Each .output is a view of its own, computed and materialized; the
# facts of an .input R are in a table R_in, read by .table and a rule. as_views.txt says which
# programs a view takes, and why not the others.
# Law V2 (section 12) as well: the same views incremental, made when half of the facts are there.
# The others come, some go, all go and come again, and each time a kept view has a computed one's rows.
# And a computed view that is asked (section 16): by the values of some of its columns, as constants, from a correlated query and
# from a join, it gives what the materialized one has. "asked 3/4": of 4 sets of columns, 3 are asked of a recursion, and by the 4th
# the condition goes into the tables that are read, or nothing of it does. "a program 2": by 2 sets the view is still the engine of
# programs' (docs/query-core-design.md, 9).
#
#   as_views.py --deem PATH --msql PATH [--update] [--keep DIR] [NAME...]

import argparse
import concurrent.futures
import os
import re
import subprocess
import sys
import tempfile

ap = argparse.ArgumentParser()
ap.add_argument("--deem", required=True)
ap.add_argument("--msql", required=True)
ap.add_argument("--update", action="store_true")
ap.add_argument("--keep")
ap.add_argument("names", nargs="*")
args = ap.parse_args()

here = os.path.dirname(os.path.abspath(__file__))
corpus = os.path.join(here, "souffle")
snapshot = os.path.join(here, "as_views.txt")

# Far too slow for a test in any engine without its order of joins.
SLOW = {"inline_nqueens"}

NAME = r"[A-Za-z_?][A-Za-z0-9_?]*(?:\.[A-Za-z_?][A-Za-z0-9_?]*)*"
DIRECTIVE = re.compile(r"\.(input|output|printsize|limitsize)\b(?!\s*\()\s*(" + NAME + r"(?:\s*,\s*" + NAME + r")*)\s*(\([^)]*\))?")
SQL_TYPES = {"number": "bigint", "float": "double precision", "symbol": "text"}


class NotTaken(Exception):
    pass


def without_comments(text):
    # Strings stay as they are.
    return re.sub(r'"(?:\\.|[^"\\])*"|//[^\n]*|/\*.*?\*/', lambda m: m.group(0) if m.group(0)[0] == '"' else " ", text, flags=re.S)


def included(path, seen=()):
    with open(path, encoding="utf-8") as f:
        text = f.read()
    def sub(m):
        p = os.path.join(os.path.dirname(path), m.group(1))
        return included(p, seen + (path,)) if p not in seen and os.path.exists(p) else m.group(0)
    return re.sub(r'^\s*[.#]include\s+"([^"]*)"', sub, text, flags=re.M)


def base_type(t, text, depth=0):
    if t in SQL_TYPES or t == "unsigned":
        return t
    if depth < 20:
        m = re.search(r"\.type\s+" + re.escape(t) + r"\s*(?:<:|=)\s*(\S+)", text)
        if m and m.group(1) not in ("[", "$") and re.fullmatch(NAME, m.group(1).rstrip("|")):
            return base_type(m.group(1), text, depth + 1)
        m = re.search(r"\.(number|symbol)_type\s+" + re.escape(t) + r"\b", text)
        if m:
            return m.group(1)
        if re.search(r"\.type\s+" + re.escape(t) + r"\s*(?=[.\n])", text):
            return "symbol"
    raise NotTaken(f"a type of the facts, {t}")


def params(p):
    r = {}
    for m in re.finditer(r'(\w+)\s*=\s*(?:"((?:\\.|[^"\\])*)"|([^,)\s]+))', p or ""):
        r[m.group(1)] = (m.group(2) or "").encode().decode("unicode_escape") if m.group(3) is None else m.group(3)
    return r


def number(c):
    return int(c, 0) if re.match(r"[+-]?0[xXbB]", c) else int(c)


def quoted(s):
    return "'" + s.replace("'", "''") + "'"


def tables(text, facts, script):
    # The .inputs' tables, and what stands in the program for them.
    lines = []
    done = set()
    for m in DIRECTIVE.finditer(text):
        if m.group(1) != "input":
            continue
        for rel in re.split(r"\s*,\s*", m.group(2)):
            if rel in done:
                continue
            done.add(rel)
            d = re.search(r"\.decl\s+(?:" + NAME + r"\s*,\s*)*" + re.escape(rel) + r"\s*(?:,\s*" + NAME + r"\s*)*\(([^)]*)\)", text)
            if not d or "." in rel:
                raise NotTaken(f"the facts of {rel}, of a component")
            types = [base_type(a.split(":")[1].strip(), text) for a in d.group(1).split(",") if a.strip()]
            if "unsigned" in types:
                raise NotTaken("facts of unsigned")
            if not types:
                raise NotTaken("facts without columns")
            p = params(m.group(3))
            if p.get("IO", "file") != "file" or set(p) - {"IO", "filename", "delimiter"}:
                raise NotTaken("facts of " + ", ".join(sorted(set(p) - {"filename", "delimiter"})))
            cols = [f"c{i}" for i in range(len(types))]
            table = rel.replace("?", "_") + "_in"
            script.append(f"CREATE TABLE {quoted(table)[1:-1].lower()}(" + ", ".join(f"{c} {SQL_TYPES[t]} NOT NULL" for c, t in zip(cols, types)) + ");")
            path = os.path.join(facts, p.get("filename", rel + ".facts"))
            if not os.path.exists(path):
                raise NotTaken(f"no file of facts of {rel}")
            with open(path, encoding="utf-8", newline="\n") as f:
                rows = f.read().split("\n")
            if rows and not rows[-1]:
                rows.pop()
            values = []
            for row in rows:
                cells = row.split(p.get("delimiter", "\t"))
                if len(cells) != len(types):
                    raise NotTaken(f"facts of {rel} that are not {len(types)} cells")
                values.append("(" + ", ".join(quoted(c) if t != "number" else quoted(str(number(c))) for c, t in zip(cells, types)) + ")")
            for i in range(0, len(values), 500):
                script.append(f"INSERT INTO {table.lower()} VALUES " + ", ".join(values[i:i + 500]) + ";")
            v = ", ".join(f"x{i}" for i in range(len(types)))
            lines.append(f".table {table.lower()}({', '.join(cols)})\n{rel}({v}) :- {table.lower()}({v}).")
    return "\n".join(lines)


def outputs(text):
    r = []
    for m in DIRECTIVE.finditer(text):
        if m.group(1) == "output":
            for rel in re.split(r"\s*,\s*", m.group(2)):
                if (rel, m.group(3)) not in r:
                    r.append((rel, m.group(3)))
    return r


def cell_key(c):
    try:
        x = float(c)
        return ("n", "nan" if x != x else repr(float(f"{x:.12g}")))
    except ValueError:
        return ("s", c)


def key(line):
    return tuple(cell_key(c) for c in line.split("\t"))


def copy_text(line):
    return re.sub(r"\\(.)", lambda m: {"n": "\n", "t": "\t", "r": "\r", "b": "\b", "f": "\f", "v": "\v"}.get(m.group(1), m.group(1)), line)


def compare(name, work):
    d = os.path.join(corpus, name)
    facts = os.path.join(d, "facts") if os.path.isdir(os.path.join(d, "facts")) else d
    text = without_comments(included(os.path.join(d, name + ".dl")))
    script = ["\\set VERBOSITY verbose"]
    reads = tables(text, facts, script)
    outs = outputs(text)
    if not outs:
        raise NotTaken("no output")
    body = DIRECTIVE.sub(" ", text)
    for i, (rel, p) in enumerate(outs):
        program = f"{body}\n{reads}\n.output {rel}\n"
        tag = "$dl$"
        script += [f"\\echo @view {i}", f"CREATE VIEW v{i} AS DATALOG {tag}{program}{tag};",
                   f"CREATE MATERIALIZED VIEW m{i} AS DATALOG {tag}{program}{tag};",
                   f"\\echo @columns {i}",
                   f"SELECT attname, atttypid::regtype FROM pg_attribute WHERE attrelid = 'v{i}'::regclass AND attnum > 0 ORDER BY attnum;",
                   f"\\echo @rows {i}", f"COPY (SELECT * FROM v{i}) TO STDOUT;",
                   f"\\echo @less {i}", f"SELECT count(*) FROM (TABLE v{i} EXCEPT TABLE m{i} UNION ALL (TABLE m{i} EXCEPT TABLE v{i})) d;"]
    path = os.path.join(work, name + ".sql")
    with open(path, "w", encoding="utf-8") as f:
        f.write("\n".join(script) + "\n")
    r = subprocess.run([args.msql, "-q", "-A", "-t", "-f", path], capture_output=True, text=True, timeout=300)
    said, now = {}, None
    # COPY's rows have no raw line ends, so a line is a row.
    for line in r.stdout.split("\n"):
        if line.startswith("@"):
            now = said.setdefault(line, [])
        elif now is not None:
            now.append(line)
    errors = [l for l in r.stderr.splitlines() if "ERROR" in l]
    if errors:
        what = re.sub(r"^.*?ERROR:\s*", "", errors[0])
        raise NotTaken(what)
    out = os.path.join(work, name + ".out")
    os.makedirs(out, exist_ok=True)
    subprocess.run([args.deem, os.path.join(d, name + ".dl"), "-F", facts, "-D", out], check=True, capture_output=True, timeout=300)
    for i, (rel, p) in enumerate(outs):
        p = params(p)
        file = os.path.join(out, p.get("filename", rel + ".csv"))
        if not os.path.exists(file):
            raise NotTaken(f"deem writes no file of {rel}")
        with open(file, encoding="utf-8", newline="\n") as f:
            want = f.read().split("\n")[:-1]
        if p.get("headers", "false") == "true":
            want = want[1:]
        want = [w.replace(p["delimiter"], "\t") for w in want] if "delimiter" in p else want
        rows = said[f"@rows {i}"]
        while rows and not rows[-1] and len(rows) > len(want):
            rows.pop()
        got = "\n".join(copy_text(l) for l in rows).split("\n") if rows else []
        if sorted(map(key, got)) != sorted(map(key, want)):
            a, b = sorted(map(key, got)), sorted(map(key, want))
            return f"{name}: FAILED: {rel}: {len(got)} rows, not {len(want)}", f"only in SQL {[x for x in a if x not in b][:3]}, only in Datalog {[x for x in b if x not in a][:3]}"
        if [l for l in said[f"@less {i}"] if l] != ["0"]:
            return f"{name}: FAILED: {rel}: materialized is another", ""
    said_of, wrong = incremental(name, work, script, outs, body, reads)
    if not wrong:
        shapes = [([c.split("|") for c in said[f"@columns {i}"] if c], [copy_text(l) for l in said[f"@rows {i}"]]) for i in range(len(outs))]
        by, wrong = asked(name, work, script, shapes)
        said_of += "; " + by
    if wrong:
        return f"{name}: FAILED: {wrong}", ""
    return f"{name}: equal, {len(outs)} view{'s' if len(outs) > 1 else ''}; {said_of}", ""


def asked(name, work, script, shapes):
    text = [l for l in script if not l.startswith(("COPY", "SELECT", "\\echo"))]
    for l in [l for l in text if l.startswith("CREATE TABLE")]:
        table, columns = l.split("(", 1)
        text += [f"CREATE INDEX ON {table.split()[-1]}({c.split()[0]});" for c in columns.split(", ")]
    questions = 0
    for i, (columns, rows) in enumerate(shapes):
        n = len(columns)
        sets = [[c for c in range(n) if s >> c & 1] for s in range(1, 1 << n)] if n <= 3 else [*[[c] for c in range(n)], [0, 1], list(range(n))]
        for s in sets:
            questions += 1
            ident = lambda c: '"' + columns[c][0].replace('"', '""') + '"'
            cols = ", ".join(map(ident, s))
            k = f"k{questions}"
            text.append(f"CREATE TABLE {k} AS SELECT DISTINCT {cols} FROM m{i} ORDER BY {cols} LIMIT 4;")
            from_v = " AND ".join(f"x.{ident(c)} = k.{ident(c)}" for c in s)
            from_m = " AND ".join(f"coalesce(x.{ident(c)}) = k.{ident(c)}" for c in s)
            v, m = f"SELECT x.* FROM v{i} x WHERE {from_v}", f"SELECT x.* FROM m{i} x WHERE {from_m}"
            text.append(f"SELECT 'each', '{k}', count(*) FROM {k} k, LATERAL (({v} EXCEPT ALL {m}) UNION ALL ({m} EXCEPT ALL {v})) d;")
            v, m = f"SELECT x.* FROM {k} k JOIN v{i} x ON {from_v}", f"SELECT x.* FROM {k} k JOIN m{i} x ON {from_m}"
            text.append(f"SELECT 'join', '{k}', count(*) FROM (({v} EXCEPT ALL {m}) UNION ALL ({m} EXCEPT ALL {v})) d;")
            cells = [r.split("\t") for r in (rows[len(rows) // 2:len(rows) // 2 + 1] or [""])]
            cells = cells[0] if len(cells[0]) == n else ["1"] * n
            cells = [c if c or columns[i][1] == "text" else "1" for i, c in enumerate(cells)]
            for row in (cells, ["-77"] * n):
                is_v = " AND ".join(f"{ident(c)} = {quoted(row[c])}::{columns[c][1]}" for c in s)
                is_m = " AND ".join(f"coalesce({ident(c)}) = {quoted(row[c])}::{columns[c][1]}" for c in s)
                v, m = f"SELECT * FROM v{i} WHERE {is_v}", f"SELECT * FROM m{i} WHERE {is_m}"
                text.append(f"SELECT 'constants', '{k}', count(*) FROM (({v} EXCEPT ALL {m}) UNION ALL ({m} EXCEPT ALL {v})) d;")
            text += ["\\echo -- question", f"EXPLAIN {v};"]
    path = os.path.join(work, name + ".asked.sql")
    with open(path, "w", encoding="utf-8") as f:
        f.write("\n".join(text) + "\n")
    r = subprocess.run([args.msql, "-q", "-A", "-t", "-f", path], capture_output=True, text=True, timeout=300)
    errors = [re.sub(r"^.*?ERROR:\s*", "", l) for l in r.stderr.splitlines() if "ERROR" in l]
    lines = [l for l in r.stdout.split("\n") if re.match(r"(each|join|constants)\|", l)]
    if errors or len(lines) != 4 * questions or any(not l.endswith("|0") for l in lines):
        return "", f"asked: {errors[:1]} {[l for l in lines if not l.endswith('|0')][:3]} {len(lines)} of {4 * questions}"
    plans = r.stdout.split("-- question\n")[1:]
    programs = sum("Datalog Program" in p for p in plans)
    return f"asked {sum('asked by' in p for p in plans)}/{questions}" + (f", a program {programs}" if programs else ""), None


def incremental(name, work, script, outs, body, reads):
    creates = [l for l in script if l.startswith("CREATE TABLE")]
    inserts = [l for l in script if l.startswith("INSERT")]
    first, then = [], []
    for l in inserts:
        head, values = l.rstrip(";").split(" VALUES ", 1)
        rows = re.findall(r"\((?:'(?:[^']|'')*'(?:, )?)*\)", values)
        half = len(rows) // 2
        for part, to in ((rows[:half], first), (rows[half:], then)):
            if part:
                to.append(f"{head} VALUES {', '.join(part)};")
    names = [l.split("(")[0].split()[-1] for l in creates]
    views = range(len(outs))
    same = [f"SELECT 'v{i}', count(*) FROM (TABLE v{i} EXCEPT ALL TABLE i{i} UNION ALL (TABLE i{i} EXCEPT ALL TABLE v{i})) d;" for i in views]
    text = ["\\set VERBOSITY verbose", *creates, *first]
    for i, (rel, p) in enumerate(outs):
        program = f"{body}\n{reads}\n.output {rel}\n"
        text += [f"CREATE VIEW v{i} AS DATALOG $dl${program}$dl$;",
                 f"CREATE MATERIALIZED VIEW i{i} WITH (incremental = true) AS DATALOG $dl${program}$dl$;"]
    text += ["\\echo @made", "SELECT relname FROM pg_class WHERE relkind = 'm' ORDER BY 1;", "\\echo @same", *same, *then, *same]
    text += [f"DELETE FROM {t} WHERE c0 = (SELECT max(c0) FROM {t}) OR c0 = (SELECT min(c0) FROM {t});" for t in names]
    text += same + ["BEGIN;"] + [f"TRUNCATE {t};" for t in names] + same + first + ["ROLLBACK;"] + same
    path = os.path.join(work, name + ".kept.sql")
    with open(path, "w", encoding="utf-8") as f:
        f.write("\n".join(text) + "\n")
    r = subprocess.run([args.msql, "-q", "-A", "-t", "-f", path], capture_output=True, text=True, timeout=300)
    errors = [re.sub(r"^.*?ERROR:\s*", "", l) for l in r.stderr.splitlines() if "ERROR" in l]
    made, _, compared = r.stdout.partition("@same")
    made = [l for l in made.split("\n") if re.fullmatch(r"i\d+", l)]
    if len(made) < len(outs):
        return f"{len(made)} kept: {errors[0] if errors else '?'}", None
    lines = [l for l in compared.split("\n") if l]
    if errors or len(lines) != 5 * len(outs) or any(not l.endswith("|0") for l in lines):
        return "", f"kept: {errors[:1]} {[l for l in lines if not l.endswith('|0')][:3]}"
    return "kept", None


def run(name, work):
    if name in SLOW:
        return f"{name}: not taken: slow", ""
    try:
        return compare(name, work)
    except NotTaken as e:
        return f"{name}: not taken: {e}", ""
    except Exception as e:
        return f"{name}: FAILED: {type(e).__name__}: {e}", ""


names = args.names or sorted(n for n in os.listdir(corpus) if os.path.isdir(os.path.join(corpus, n)))
with tempfile.TemporaryDirectory() as tmp:
    work = args.keep or tmp
    with concurrent.futures.ThreadPoolExecutor(8) as pool:
        results = list(pool.map(lambda n: run(n, work), names))
got = [line for line, _ in results]
failed = [r for r in results if "FAILED" in r[0]]
for line, err in failed:
    print(line + ("\n    " + err if err else ""))
print(sum(": equal" in l for l in got), "of", len(got), "programs equal")
if args.names or failed:
    print("\n".join(got) if args.names else "")
    sys.exit(1 if failed else 0)
if args.update:
    with open(snapshot, "w") as f:
        f.write("\n".join(got) + "\n")
    sys.exit(0)
with open(snapshot) as f:
    want = f.read().splitlines()
for l in sorted(set(want) - set(got)):
    print("- " + l)
for l in sorted(set(got) - set(want)):
    print("+ " + l)
sys.exit(want != got)
