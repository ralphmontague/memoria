// Copyright 2026 Ralph Montague
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include <memoria/ee/pack.hpp>

namespace memoria::ee {

namespace {

struct Writer {
    std::string out;

    void number(uint64_t v)
    {
        for (; v >= 128; v >>= 7) {
            out.push_back(char(v | 128));
        }
        out.push_back(char(v));
    }
    void text(std::string_view s)
    {
        number(s.size());
        out.append(s);
    }
    void loc(Loc l)
    {
        number(uint64_t(l.line));
        number(uint64_t(l.column));
    }
    void expr(const ExprPtr& e)
    {
        if (!e) {
            return number(0);
        }
        number(1 + uint64_t(e->op));
        number(uint64_t(e->literal_float) | uint64_t(e->literal_unsigned) << 1 | uint64_t(e->literal_string) << 2);
        loc(e->loc);
        text(e->name);
        text(e->text);
        number(e->args.size());
        for (const auto& a: e->args) {
            expr(a);
        }
        body(e->body);
    }
    void atom(const Atom& a)
    {
        number(uint8_t(a.change));
        text(a.rel);
        loc(a.loc);
        number(a.args.size());
        for (const auto& e: a.args) {
            expr(e);
        }
    }
    void body(const std::vector<Literal>& literals)
    {
        number(literals.size());
        for (const auto& l: literals) {
            number(uint64_t(l.kind));
            if (l.kind == LitKind::constraint) {
                expr(l.cond);
            }
            else {
                atom(l.atom);
            }
        }
    }
};

struct Reader {
    std::string_view in;

    uint64_t number()
    {
        uint64_t v = 0;
        for (int shift = 0;; shift += 7) {
            const auto b = uint8_t(in.front());
            in.remove_prefix(1);
            v |= uint64_t(b & 127) << shift;
            if (b < 128) {
                return v;
            }
        }
    }
    std::string text()
    {
        const size_t n = number();
        std::string s(in.substr(0, n));
        in.remove_prefix(n);
        return s;
    }
    Loc loc()
    {
        Loc l;
        l.line = decltype(l.line)(number());
        l.column = decltype(l.column)(number());
        return l;
    }
    ExprPtr expr()
    {
        const uint64_t op = number();
        if (op == 0) {
            return nullptr;
        }
        auto e = std::make_shared<Expr>();
        e->op = ExprOp(op - 1);
        const uint64_t literal = number();
        e->literal_float = literal & 1;
        e->literal_unsigned = literal & 2;
        e->literal_string = literal & 4;
        e->loc = loc();
        e->name = text();
        e->text = text();
        e->args.resize(number());
        for (auto& a: e->args) {
            a = expr();
        }
        e->body = body();
        return e;
    }
    Atom atom()
    {
        Atom a;
        a.change = char(number());
        a.rel = text();
        a.loc = loc();
        a.args.resize(number());
        for (auto& e: a.args) {
            e = expr();
        }
        return a;
    }
    std::vector<Literal> body()
    {
        std::vector<Literal> literals(number());
        for (auto& l: literals) {
            l.kind = LitKind(number());
            if (l.kind == LitKind::constraint) {
                l.cond = expr();
            }
            else {
                l.atom = atom();
            }
        }
        return literals;
    }
};

}

std::string pack(const Rule& rule)
{
    Writer w;
    w.atom(rule.head);
    w.body(rule.body);
    w.loc(rule.loc);
    w.text(rule.phase);
    w.text(rule.text);
    w.out.shrink_to_fit();
    return std::move(w.out);
}

Rule unpack(std::string_view bytes)
{
    Reader r{bytes};
    Rule rule;
    rule.head = r.atom();
    rule.body = r.body();
    rule.loc = r.loc();
    rule.phase = r.text();
    rule.text = r.text();
    return rule;
}

}
