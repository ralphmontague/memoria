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


#include <memoria/circuit/demand.hpp>

#include <algorithm>
#include <format>
#include <functional>
#include <set>

namespace memoria::circuit {

using ee::Atom;
using ee::Expr;
using ee::ExprOp;
using ee::ExprPtr;
using ee::Literal;
using ee::LitKind;

ExprPtr copy_of(const ExprPtr& e)
{
    if (!e) {
        return e;
    }
    auto c = std::make_shared<Expr>(*e);
    for (auto& a: c->args) {
        a = copy_of(a);
    }
    c->body = copy_of(std::move(c->body));
    return c;
}

std::vector<Literal> copy_of(std::vector<Literal> body)
{
    for (auto& l: body) {
        for (auto& a: l.atom.args) {
            a = copy_of(a);
        }
        l.cond = copy_of(l.cond);
    }
    return body;
}

ee::Rule copy_of(ee::Rule rule)
{
    for (auto& a: rule.head.args) {
        a = copy_of(a);
    }
    rule.body = copy_of(std::move(rule.body));
    return rule;
}

namespace {

using Names = std::set<std::string>;

class Rewriting {
public:
    Rewriting(size_t stage, const Demand& demand): stage_(stage), demand_(demand) {}

    std::vector<Literal> before;            // what binds, in the order it is taken
    Names bound;
    Names computed;                         // of those: the values that no row has
    std::vector<ee::Rule> asks;

    // The atoms of a body on demand read their forms.
    Expected<void> body(std::vector<Literal>& body)
    {
        // What can be decided at once; then the kept relations that share a variable with what is known, the most columns known
        // first and as written among equals; then what is on demand, for it is to be asked for as little as may be; and a kept
        // one that shares nothing only if nothing else is left, or to begin with.
        std::vector<uint8_t> done(body.size());
        for (size_t i = 0; i < body.size(); i++) {
            if (body[i].kind == LitKind::constraint && !bound.empty()) {
                apart(body, i);
            }
        }
        done.resize(body.size());
        while (true) {
            size_t best = body.size();
            std::pair<int, int> most{-1, 0};
            for (size_t i = 0; i < body.size() && best == body.size(); i++) {
                if (!done[i] && body[i].kind == LitKind::constraint && decides(*body[i].cond)) {
                    done[i] = 1;
                    before.push_back(body[i]);
                    i = size_t(-1);                             // more may be known
                }
            }
            for (size_t i = 0; i < body.size(); i++) {
                if (done[i] || body[i].kind != LitKind::atom) {
                    continue;
                }
                int columns = 0;
                bool shares = before.empty();
                for (const auto& a: body[i].atom.args) {
                    columns += knows(*a);
                    shares |= a->op == ExprOp::var && bound.contains(a->name);
                }
                const bool kept = !demand_.relation(body[i].atom) || (demand_.looked_up && demand_.looked_up(body[i].atom));
                const std::pair known{kept && shares ? 3 : !kept && columns ? 2 : kept ? 1 : 0, columns};
                if (known > most) {
                    most = known;
                    best = i;
                }
            }
            if (best == body.size()) {
                break;
            }
            done[best] = 1;
            Atom& a = body[best].atom;
            const bool binds = demand_.binds(a);
            LOGOS_TRY_VOID(ask(a));
            if (binds) {
                before.push_back(body[best]);
                for (const auto& x: a.args) {
                    if (x->op == ExprOp::var) {
                        bound.insert(x->name);
                        computed.erase(x->name);
                    }
                }
            }
        }
        for (Literal& l: body) {
            if (l.kind == LitKind::negation) {
                LOGOS_TRY_VOID(ask(l.atom));
            }
            if (l.kind == LitKind::constraint) {
                LOGOS_TRY_VOID(aggregates(*l.cond));
            }
            for (auto& x: l.atom.args) {
                LOGOS_TRY_VOID(aggregates(*x));
            }
        }
        return {};
    }

    Expected<void> aggregates(Expr& e)
    {
        for (auto& a: e.args) {
            LOGOS_TRY_VOID(aggregates(*a));
        }
        if (e.op != ExprOp::aggregate) {
            return {};
        }
        Rewriting inner(stage_, demand_);
        inner.before = before;
        inner.bound = bound;
        inner.computed = computed;
        LOGOS_TRY_VOID(inner.body(e.body));
        std::ranges::move(inner.asks, std::back_inserter(asks));
        return {};
    }

private:
    size_t stage_;
    const Demand& demand_;

    // `x = range(1, n)` gives x its values. If x is known by what is asked it would be a test, and a range is none: another variable has
    // the values, and x is equal to it.
    void apart(std::vector<Literal>& body, size_t at)
    {
        const Expr& e = *body[at].cond;
        if (e.op != ExprOp::functor || e.name != "=" || e.args.size() != 2) {
            return;
        }
        for (const size_t side: {0, 1}) {
            if (e.args[side]->op != ExprOp::var || e.args[1 - side]->op != ExprOp::functor ||
                e.args[1 - side]->name != "range") {
                continue;
            }
            auto value = std::make_shared<Expr>(*e.args[side]);
            value->name = std::format("range at {}:{}", e.loc.line, e.loc.column);      // not one of an aggregate's, or around it
            Literal equal = body[at];
            equal.cond = std::make_shared<Expr>(e);
            equal.cond->args = {e.args[side], value};
            body[at].cond = std::make_shared<Expr>(e);
            body[at].cond->args[side] = std::move(value);
            body.push_back(std::move(equal));
            return;
        }
    }

    bool knows(const Expr& e) const
    {
        switch (e.op) {
            case ExprOp::constant: return true;
            case ExprOp::var: return bound.contains(e.name);
            case ExprOp::functor: return std::ranges::all_of(e.args, [&](const auto& a) { return knows(*a); });
            default: return false;
        }
    }

    bool computes(const Expr& e) const
    {
        return e.op == ExprOp::functor || (e.op == ExprOp::var && computed.contains(e.name));
    }

    // A test of what is known, or `x = ..` of it.
    bool decides(const Expr& e)
    {
        if (e.op == ExprOp::functor && e.name == "=" && e.args.size() == 2) {
            for (const size_t side: {0, 1}) {
                const Expr& x = *e.args[side];
                const Expr& value = *e.args[1 - side];
                if (x.op == ExprOp::var && knows(value)) {
                    if (bound.insert(x.name).second && computes(value)) {
                        computed.insert(x.name);
                    }
                    return true;
                }
            }
        }
        return knows(e);
    }

    Expected<void> ask(Atom& a)
    {
        const auto relation = demand_.relation(a);
        if (!relation) {
            return {};
        }
        Form f{*relation, 0, stage_};
        ee::Rule r;
        const bool any = !demand_.computed || demand_.computed(a);
        for (size_t c = 0; c < a.args.size() && c < 64; c++) {
            if (knows(*a.args[c]) && (any || !computes(*a.args[c]))) {
                f.known |= uint64_t{1} << c;
                r.head.args.push_back(copy_of(a.args[c]));
            }
        }
        LOGOS_TRY(const FormNames names, demand_.form(f));
        if (names.asked.empty()) {
            return {};
        }
        r.loc = r.head.loc = a.loc;
        r.head.rel = names.asked;
        r.body = copy_of(before);
        a.rel = names.rows;
        // It asks what it is asked: nothing new.
        if (r.body.size() == 1 && r.body[0].kind == LitKind::atom && r.body[0].atom.rel == r.head.rel &&
            std::ranges::equal(r.body[0].atom.args, r.head.args, [](const auto& x, const auto& y) {
                return x->op == y->op && x->name == y->name && x->text == y->text && x->op != ExprOp::functor; })) {
            return {};
        }
        asks.push_back(std::move(r));
        return {};
    }
};

void names_in(const Expr& e, Names& outside, Names& inside)
{
    if (e.op == ExprOp::var) {
        outside.insert(e.name);
    }
    Names& of = e.op == ExprOp::aggregate ? inside : outside;
    for (const auto& a: e.args) {
        names_in(*a, of, inside);
    }
    for (const auto& l: e.body) {
        if (l.cond) {
            names_in(*l.cond, of, inside);
        }
        for (const auto& a: l.atom.args) {
            names_in(*a, of, inside);
        }
    }
}

// The variables that the body has in aggregates alone. In the head they are taken from the row that a `min`, a `max` or a `pick` chooses, and have a
// value by that alone: if one was asked for, the choice would be among the rows that have this value. And the result of an aggregate that has
// another variable of this name within, `n = count : { n = range(1, x) }`: if it was known before, it would be that one.
Names chosen_in(const std::vector<Literal>& body)
{
    Names outside, inside, results;
    for (const auto& l: body) {
        for (const auto& a: l.atom.args) {
            names_in(*a, outside, inside);
        }
        if (!l.cond) {
            continue;
        }
        names_in(*l.cond, outside, inside);
        for (const size_t side: {0, 1}) {
            if (l.cond->name != "=" || l.cond->args.size() != 2 || l.cond->args[side]->op != ExprOp::var) {
                continue;
            }
            Names beside, within;
            names_in(*l.cond->args[1 - side], beside, within);
            if (within.contains(l.cond->args[side]->name)) {
                results.insert(l.cond->args[side]->name);
            }
        }
    }
    std::erase_if(inside, [&](const auto& n) { return outside.contains(n) && !results.contains(n); });
    return inside;
}

bool reads(const Expr& e, const Names& of)
{
    return (e.op == ExprOp::var && of.contains(e.name)) || std::ranges::any_of(e.args, [&](const auto& a) { return reads(*a, of); });
}

}

Expected<OnDemand> on_demand(const ee::Rule& given, size_t stage, const std::optional<Form>& head, const Demand& demand)
{
    OnDemand out{copy_of(given), {}};
    ee::Rule& r = out.rule;
    Rewriting w(stage, demand);
    std::vector<Literal> first;
    if (head) {
        const Names chosen = chosen_in(r.body);
        LOGOS_TRY(const FormNames names, demand.form(*head));
        Literal asked;
        asked.kind = LitKind::atom;
        asked.atom.rel = names.asked;
        asked.atom.loc = r.head.loc;
        asked.atom.first = true;
        for (size_t c = 0; c < r.head.args.size() && c < 64; c++) {
            if (!(head->known >> c & 1)) {
                continue;
            }
            ExprPtr& a = r.head.args[c];
            if (reads(*a, chosen)) {
                // All that it may be; who asks takes what it asked for.
                auto any = std::make_shared<Expr>();
                any->op = ExprOp::unnamed;
                any->loc = a->loc;
                asked.atom.args.push_back(std::move(any));
                continue;
            }
            if (a->op == ExprOp::var || a->op == ExprOp::constant) {
                asked.atom.args.push_back(copy_of(a));
                continue;
            }
            // `r(x + 1)`, asked with v: v = x + 1.
            auto v = std::make_shared<Expr>();
            v->op = ExprOp::var;
            v->loc = a->loc;
            v->name = std::format("asked {}", c);
            Literal is;
            is.kind = LitKind::constraint;
            is.cond = std::make_shared<Expr>();
            is.cond->op = ExprOp::functor;
            is.cond->name = "=";
            is.cond->loc = a->loc;
            is.cond->args = {v, a};
            r.body.push_back(std::move(is));
            asked.atom.args.push_back(copy_of(v));
            a = v;
        }
        for (const auto& a: asked.atom.args) {
            if (a->op == ExprOp::var) {
                w.bound.insert(a->name);
            }
        }
        r.head.rel = names.rows;
        w.before.push_back(asked);
        first.push_back(std::move(asked));
    }
    LOGOS_TRY_VOID(w.body(r.body));
    for (auto& a: r.head.args) {
        LOGOS_TRY_VOID(w.aggregates(*a));
    }
    r.body.insert(r.body.begin(), std::make_move_iterator(first.begin()), std::make_move_iterator(first.end()));
    out.asks = std::move(w.asks);
    return out;
}

}
