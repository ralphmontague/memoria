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
"""The sql-ir items of a %nodes grammar's tree (docs/sql-ir-design.md, R4), made from the
grammar once; the items are kept by hand after, and `sql.ir.grammars` (peg_gen_cpp
--check-schema) checks them against the grammar.

usage: scripts/sql-ir-items.py GRAMMAR PACKAGE > ITEMS.logos

What each action writes at a field is typed by what the grammar captures there:
- a token or a string constant: `&str`;
- a rule: the nodes its alternatives build (one code: `WRef<S>`, more: `WAny`), or what
  an alternative without an action passes on;
- `X?`: `Option` of X's; `X*`, `X+`: `WSeq` of X's (the array is written, maybe empty);
  `$...`: `WSeq` of the rules' captures;
- a field some alternative of the node leaves out, or one that may be null: `Option`.
A field of mixed kinds is `WAny`: sums by role come with the reader (M4).
"""

import re
import sys

# ---------------------------------------------------------------- the grammar's text

def strip_comments(text):
    out = []
    i = 0
    while i < len(text):
        c = text[i]
        if c == '"' or c == "'":
            j = i + 1
            while j < len(text) and text[j] != c:
                j += 2 if text[j] == '\\' else 1
            out.append(text[i:j + 1])
            i = j + 1
        elif text.startswith('//', i):
            j = text.find('\n', i)
            i = len(text) if j < 0 else j
        else:
            out.append(c)
            i += 1
    return ''.join(out)


def block(text, name):
    m = re.search(r'^%' + name + r'\s*\{', text, re.M)
    if not m:
        return None
    depth = 0
    for i in range(m.end() - 1, len(text)):
        if text[i] == '{':
            depth += 1
        elif text[i] == '}':
            depth -= 1
            if depth == 0:
                return text[m.end():i]
    raise SystemExit(f'%{name}: no closing brace')


def numbered(body):
    r = {}
    for m in re.finditer(r'\b([A-Z_][A-Z_0-9]*)\s*=\s*(\d+)', body):
        r[m.group(1)] = int(m.group(2))
    return r

# ---------------------------------------------------------------- the rules' syntax

TOKEN_RE = re.compile(r'\s*(<-|=>|\$\.\.\.|\$\d+|[A-Za-z_][A-Za-z_0-9]*|"(?:[^"\\]|\\.)*"|\'(?:[^\'\\]|\\.)*\'|[()/?*+&!{}:,.])')


def tokens(text):
    pos = 0
    r = []
    while True:
        m = TOKEN_RE.match(text, pos)
        if not m:
            if text[pos:].strip():
                raise SystemExit(f'cannot read the rules at: {text[pos:pos + 60]!r}')
            return r
        r.append(m.group(1))
        pos = m.end()


class P:
    def __init__(self, toks):
        self.t = toks
        self.i = 0

    def peek(self, k=0):
        return self.t[self.i + k] if self.i + k < len(self.t) else None

    def take(self, want=None):
        x = self.peek()
        if want is not None and x != want:
            raise SystemExit(f'expected {want!r}, got {x!r} at token {self.i}')
        self.i += 1
        return x

    def rules(self):
        r = {}
        order = []
        while self.peek() is not None:
            name = self.take()
            self.take('<-')
            r[name] = self.alts()
            order.append(name)
        return r, order

    def alts(self):
        a = [self.seq()]
        while self.peek() == '/':
            self.take()
            a.append(self.seq())
        return ('alts', a)

    def at_rule_start(self):
        return self.peek(1) == '<-'

    def seq(self):
        items = []
        action = None
        while True:
            x = self.peek()
            if x is None or x in ('/', ')') or self.at_rule_start():
                break
            if x == '=>':
                self.take()
                action = self.action()
                break
            items.append(self.prefixed())
        return ('seq', items, action)

    def prefixed(self):
        if self.peek() in ('&', '!'):
            self.take()
            self.suffixed()
            return ('pred',)
        return self.suffixed()

    def suffixed(self):
        e = self.primary()
        while self.peek() in ('?', '*', '+'):
            op = self.take()
            e = ('opt', e) if op == '?' else ('rep', e)
        return e

    def primary(self):
        x = self.take()
        if x == '(':
            e = self.alts()
            self.take(')')
            return ('group', e)
        if x[0] in '"\'':
            return ('tok', x)
        if x == '.':
            return ('tok', x)
        if re.match(r'[a-z_][a-z_0-9]*$', x):
            return ('rule', x)
        return ('tok', x)   # a token: KW_X, IDENT, COMMA, ...

    def action(self):
        self.take('{')
        fields = {}
        while self.peek() != '}':
            k = self.take()
            self.take(':')
            v = self.take()
            fields[k] = v
            if self.peek() == ',':
                self.take()
        self.take('}')
        return fields

# ---------------------------------------------------------------- kinds of values

# A kind: 'str', 'null', 'any', ('node', CODE), ('arr', frozenset(kinds)).

class Kinds:
    def __init__(self, rules):
        self.rules = rules
        self.result = {n: frozenset() for n in rules}

    def of(self, e, rule):
        t = e[0]
        if t == 'tok':
            return frozenset({'str'})
        if t == 'pred':
            return frozenset({'null'})
        if t == 'rule':
            return self.result.get(e[1], frozenset({'any'}))
        if t == 'opt':
            return self.of(e[1], rule) | {'null'}
        if t == 'rep':
            inner = self.of(e[1], rule) - {'null'}
            return frozenset({('arr', inner)})
        if t == 'group':
            return self.alts_value(e[1], rule)
        raise SystemExit(f'kind of {e!r}')

    def alts_value(self, alts, rule):
        r = frozenset()
        for s in alts[1]:
            r |= self.seq_value(s, rule)
        return r

    def seq_value(self, s, rule):
        _, items, action = s
        if action is not None:
            return frozenset({('node', action['CODE'])}) if 'CODE' in action else frozenset({'any'})
        # A fold: X ( ... => { ... $0 ... } )*: X's or a fold's node.
        folds = [x for x in items[1:] if self.is_fold(x)]
        if items and folds:
            r = self.of(items[0], rule)
            for f in folds:
                r |= self.fold_codes(f)
            return r
        values = [x for x in items if x[0] != 'pred' and not (x[0] == 'tok')]
        if len(items) == 1:
            return self.of(items[0], rule)
        if len(values) == 1:
            return self.of(values[0], rule)
        return frozenset({'any'})

    def is_fold(self, e):
        while e[0] in ('opt', 'rep'):
            e = e[1]
        if e[0] != 'group':
            return False
        return any(s[2] is not None and '$0' in s[2].values() for s in e[1][1])

    def fold_codes(self, e):
        while e[0] in ('opt', 'rep'):
            e = e[1]
        return frozenset({('node', s[2]['CODE']) for s in e[1][1] if s[2] is not None and 'CODE' in s[2]})

    def solve(self):
        changed = True
        while changed:
            changed = False
            for n, a in self.rules.items():
                v = self.alts_value(a, n)
                if v != self.result[n]:
                    self.result[n] = v
                    changed = True

# ---------------------------------------------------------------- the nodes' fields

def actions(e, out, enclosing=None):
    """(the action's fields, its sequence's items, the fold's first item or None)"""
    t = e[0]
    if t == 'alts':
        for s in e[1]:
            actions(s, out, enclosing)
    elif t == 'seq':
        _, items, action = e
        if action is not None:
            out.append((action, items, enclosing))
        for k, x in enumerate(items):
            actions(x, out, items[0] if k > 0 else enclosing)
    elif t in ('opt', 'rep', 'group'):
        actions(e[1], out, enclosing)


def captures(items):
    """$n: the n-th item (1-based); $...: the rules' captures in order, groups' included."""
    return items


def rule_captures(e, kinds, rule):
    t = e[0]
    if t == 'rule':
        return kinds.of(e, rule) - {'null'}
    if t in ('opt', 'rep'):
        return rule_captures(e[1], kinds, rule)
    if t == 'group':
        r = frozenset()
        for s in e[1][1]:
            if s[2] is not None:
                r |= kinds.seq_value(s, rule) - {'null'}
            else:
                for x in s[1]:
                    r |= rule_captures(x, kinds, rule)
        return r
    return frozenset()


def main():
    grammar, package = sys.argv[1], sys.argv[2]
    text = open(grammar).read()
    fields = numbered(strip_comments(block(text, 'fields')))
    nodes = numbered(strip_comments(block(text, 'nodes')))
    rules, order = P(tokens(strip_comments(block(text, 'rules')))).rules()
    kinds = Kinds(rules)
    kinds.solve()

    # Each node's fields: per action, the kinds written at each key.
    per_node = {}     # CODE -> list of {field: kinds}
    for rn in order:
        acts = []
        actions(rules[rn], acts)
        for action, items, enclosing in acts:
            code = action.get('CODE')
            if code is None:
                continue
            written = {}
            for f, v in action.items():
                if f == 'CODE':
                    continue
                if v.startswith('"'):
                    k = frozenset({'str'})
                elif v == '$...':
                    elems = frozenset()
                    for x in items:
                        elems |= rule_captures(x, kinds, rn)
                    k = frozenset({('arr', elems)})
                elif v == '$0':
                    k = (kinds.of(enclosing, rn) if enclosing is not None else frozenset({'any'})) | {('node', code)}
                elif v.startswith('$'):
                    n = int(v[1:])
                    if n < 1 or n > len(items):
                        raise SystemExit(f'{rn}: {code}.{f} = {v}: no such capture')
                    k = kinds.of(items[n - 1], rn)
                else:
                    raise SystemExit(f'{rn}: {code}.{f} = {v}: a value of no kind')
                written[f] = k
            per_node.setdefault(code, []).append(written)

    names = {c: camel(c) for c in nodes}
    lines = []
    for code, num in sorted(nodes.items(), key=lambda x: x[1]):
        ws = per_node.get(code)
        if ws is None:
            continue
        keys = sorted({f for w in ws for f in w}, key=lambda f: fields[f])
        fs = []
        for f in keys:
            k = frozenset().union(*(w.get(f, frozenset()) for w in ws))
            opt = any(f not in w for w in ws) or 'null' in k
            ty = type_of(k - {'null'}, names)
            if opt:
                ty = f'Option<{ty}>'
            fs.append(f'{field_name(f)}: {ty} = {fields[f]}')
        if 'SRC_SPAN' in fields:
            fs.append(f'span: i64 = {fields["SRC_SPAN"]}')
        lines.append(f'pub schema {names[code]} : code(0x{(1 << 48) | num:016X}) {{ {", ".join(fs)} }}')
    unbuilt = [c for c in nodes if c not in per_node]
    print(header(grammar, package, fields, unbuilt))
    print('\n'.join(lines))
    # Each exported: a reader views a node by its code, any of them (the law suite too).
    print()
    print('\n'.join(f'export {names[c]};' for c, _ in sorted(nodes.items(), key=lambda x: x[1]) if c in per_node))


def type_of(k, names):
    if not k or 'any' in k:
        return 'WAny'
    if k == {'str'}:
        return '&str'
    nodes = {x[1] for x in k if isinstance(x, tuple) and x[0] == 'node'}
    arrs = [x for x in k if isinstance(x, tuple) and x[0] == 'arr']
    if nodes and len(nodes) == len(k):
        return f'WRef<{names[next(iter(nodes))]}>' if len(nodes) == 1 else 'WAny'
    if arrs and len(arrs) == len(k):
        elems = frozenset().union(*(a[1] for a in arrs))
        return f'WSeq<{type_of(elems, names)}>'
    return 'WAny'


RENAMES = {'type': 'ty', 'where': 'where_', 'from': 'from_', 'with': 'with_', 'as': 'as_', 'in': 'in_',
           'for': 'for_', 'match': 'match_', 'default': 'default_', 'struct': 'struct_', 'enum': 'enum_',
           'else': 'else_', 'schema': 'schema_'}


def field_name(f):
    n = f.lower()
    return RENAMES.get(n, n)


def camel(code):
    return ''.join(p[:1] + p[1:].lower() for p in code.split('_'))


def header(grammar, package, fields, unbuilt):
    keys = ', '.join(f'{k} {v}' for k, v in sorted(fields.items(), key=lambda x: x[1]) if k != 'CODE')
    gname = grammar.rsplit('/', 1)[-1]
    r = [
        f"// The SQL parse (grammars/{gname}), an IR of the sql-ir module (docs/sql-ir-design.md,",
        "// R4): a schema a node of the grammar's %nodes, its code CAT_AST | the node's, each field at",
        "// the grammar's %fields key, the tree as the generated parser builds it. Made from the",
        "// grammar by scripts/sql-ir-items.py once, kept by hand after; sql.ir.grammars checks it",
        "// against the grammar. A field of mixed kinds is WAny (sums by role come with M4's reader).",
        "#![no_main]",
        f"package {package};",
        "use logos.lang.writ.container;",
        "use logos.lang.writ.anyval;",
        "use logos.lang.writ.wmap;",
        "use logos.lang.writ.objdata;",
        "use logos.lang.slice;",
        "use logos.lang.ptr;",
        "use logos.lang.option;",
        "use logos.lang.result;",
        "use logos.mem.writ.el_ir;",
        "",
    ]
    import textwrap
    r += ['// ' + x for x in textwrap.wrap(f'Keys (%fields): {keys}.', 92)]
    if unbuilt:
        r += ['// ' + x for x in textwrap.wrap('Nodes no action builds (no item): ' + ', '.join(unbuilt) + '.', 92)]
    r.append('')
    return '\n'.join(r)


if __name__ == '__main__':
    main()
