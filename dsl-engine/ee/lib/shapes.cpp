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

#include <memoria/ee/shapes.hpp>

#include <cmath>
#include <cstdlib>
#include <string_view>

namespace memoria::ee {

namespace {

// A rule walked once, head first: its key, its parameters, and, when `rewrite`
// is set, the rule with variables in their place.
class Walk {
public:
    Walk(const Rule& r, bool rewrite): rule_(r), rewrite_(rewrite) {}

    std::string key;
    std::vector<ExprPtr> params;
    bool autoinc{};

    Rule run()
    {
        Rule out;
        if (rewrite_) out = rule_;
        atom(rule_.head, rewrite_ ? &out.head : nullptr);
        key += ":-";
        for (size_t i = 0; i < rule_.body.size(); i++) {
            const Literal& l = rule_.body[i];
            Literal* to = rewrite_ ? &out.body[i] : nullptr;
            if (l.kind == LitKind::constraint) {
                key += '?';
                auto e = expr(l.cond, false);
                if (to) to->cond = std::move(e);
            }
            else {
                if (l.kind == LitKind::negation) key += '!';
                atom(l.atom, to ? &to->atom : nullptr);
            }
            key += ',';
        }
        return out;
    }

private:
    const Rule& rule_;
    const bool rewrite_;

    void number(int64_t v)
    {
        key += std::to_string(v);
        key += ' ';
    }
    void text(std::string_view s)
    {
        number(int64_t(s.size()));
        key += s;
    }

    void atom(const Atom& a, Atom* to)
    {
        key += '@';
        number(a.rel_id);
        for (size_t i = 0; i < a.args.size(); i++) {
            auto e = expr(a.args[i], false);
            if (to) to->args[i] = std::move(e);
        }
    }

    static bool own(const Expr& e)
    {
        if (e.kind == Kind::boolean) return true;
        if (e.kind != Kind::float_) return false;
        const double v = std::strtod(e.text.c_str(), nullptr);
        return v == 0 || std::isnan(v);
    }

    // `keep`: the constants inside are the shape's.
    ExprPtr expr(const ExprPtr& e, bool keep)
    {
        key += char('a' + int(e->op));
        key += char('0' + int(e->kind));
        switch (e->op) {
            case ExprOp::var: number(e->var); return e;
            case ExprOp::unnamed: return e;
            case ExprOp::constant: {
                if (keep || own(*e)) {
                    key += '=';
                    text(e->text);
                    return e;
                }
                const int n = int(params.size());
                params.push_back(e);
                if (!rewrite_) return e;
                auto v = std::make_shared<Expr>();
                v->op = ExprOp::var;
                v->loc = e->loc;
                v->name = "$" + std::to_string(n);
                v->kind = e->kind;
                v->var = rule_.vars + n;
                return v;
            }
            case ExprOp::aggregate:
            case ExprOp::functor:
            case ExprOp::record: break;
        }
        text(e->name);
        autoinc = autoinc || e->name == "autoinc";
        const bool inside = keep || e->op != ExprOp::functor || e->name == "match" || e->name == "range" || e->name.starts_with('@');
        number(int64_t(e->args.size()));
        ExprPtr out = e;
        for (size_t i = 0; i < e->args.size(); i++) {
            auto x = expr(e->args[i], inside);
            if (x == e->args[i]) continue;
            // The tree may be shared (a component's instances): a copy changes.
            if (out == e) out = std::make_shared<Expr>(*e);
            out->args[i] = std::move(x);
        }
        if (e->op == ExprOp::aggregate) {
            key += '{';
            for (const auto& l: e->body) {
                key += char('0' + int(l.kind));
                if (l.kind == LitKind::constraint) {
                    expr(l.cond, true);
                    continue;
                }
                number(l.atom.rel_id);
                for (const auto& x: l.atom.args) expr(x, true);
            }
            key += '}';
            for (int w: e->witnesses) number(w);
        }
        return out;
    }
};

}

std::string shape_key(const Rule& r, std::vector<ExprPtr>& params)
{
    Walk w(r, false);
    w.run();
    params = std::move(w.params);
    return std::move(w.key);
}

Shapes fold_shapes(Analysed& a, size_t from, std::vector<ParamRow>& rows)
{
    Shapes out;
    Program& p = a.program;
    out.first_rel = int(p.rels.size());
    if (from == 0) return out;

    struct Shape {
        size_t rules{};
        int rel{-1};
    };
    std::vector<Shape> shapes;
    std::unordered_map<std::string, int> ids;
    std::vector<int> shape_of(p.rules.size(), -1);
    for (size_t i = 0; i < p.rules.size(); i++) {
        if (p.rules[i].body.empty()) continue;
        Walk w(p.rules[i], false);
        w.run();
        if (w.autoinc || w.params.empty()) continue;
        auto [it, fresh] = ids.emplace(std::move(w.key), int(shapes.size()));
        if (fresh) shapes.emplace_back();
        shapes[size_t(it->second)].rules++;
        shape_of[i] = it->second;
    }

    std::vector<Rule> rules;
    std::vector<int> new_id(p.rules.size(), -1);   // -1: a row now
    for (size_t i = 0; i < p.rules.size(); i++) {
        Rule& r = p.rules[i];
        Shape* s = shape_of[i] < 0 ? nullptr : &shapes[size_t(shape_of[i])];
        if (!s || s->rules < from) {
            new_id[i] = int(rules.size());
            rules.push_back(std::move(r));
            continue;
        }
        out.rules++;
        Walk w(r, s->rel < 0);
        Rule shaped = w.run();
        if (s->rel < 0) {
            s->rel = int(p.rels.size());
            RelDecl d;
            d.name = "$shape" + std::to_string(s->rel - out.first_rel);
            d.loc = r.loc;
            Literal l;
            l.kind = LitKind::atom;
            l.atom.rel = d.name;
            l.atom.rel_id = s->rel;
            l.atom.loc = r.loc;
            for (size_t k = 0; k < w.params.size(); k++) {
                const ExprPtr& c = w.params[k];
                d.attrs.push_back(Attr{"p" + std::to_string(k), c->kind, std::string(to_string(c->kind)), {}});
                auto v = std::make_shared<Expr>();
                v->op = ExprOp::var;
                v->loc = c->loc;
                v->name = "$" + std::to_string(k);
                v->kind = c->kind;
                v->var = r.vars + int(k);
                shaped.var_names.push_back(v->name);
                l.atom.args.push_back(std::move(v));
            }
            shaped.vars = r.vars + int(w.params.size());
            shaped.body.insert(shaped.body.begin(), std::move(l));
            p.rels.push_back(std::move(d));
            new_id[i] = int(rules.size());
            rules.push_back(std::move(shaped));
        }
        rows.push_back(ParamRow{s->rel, std::move(w.params), r.loc});
        r = Rule{};
    }
    p.rules = std::move(rules);
    for (auto& [key, id]: ids) {
        if (shapes[size_t(id)].rel >= 0) out.rel_of.emplace(key, shapes[size_t(id)].rel);
    }
    if (out.rel_of.empty()) return out;

    // The parameter relations have no rules: one stratum, before the others.
    for (auto& s: a.strata) {
        std::vector<int> kept;
        for (int r: s.rules) {
            if (new_id[size_t(r)] >= 0) kept.push_back(new_id[size_t(r)]);
        }
        s.rules = std::move(kept);
    }
    for (int& s: a.stratum_of) s++;
    Stratum params;
    for (int r = out.first_rel; r < int(p.rels.size()); r++) {
        params.rels.push_back(r);
        a.stratum_of.push_back(0);
    }
    a.strata.insert(a.strata.begin(), std::move(params));
    return out;
}

}
