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

#include "pattern.hpp"

#include <memoria/circuit/circuit.hpp>
#include <memoria/ee/values.hpp>

#include <algorithm>
#include <format>
#include <optional>

namespace memoria::circuit {

using ee::Expr;
using ee::ExprOp;
using ee::Kind;
using ee::Literal;
using ee::LitKind;
using ee::Rule;

Word word_of(Kind kind, ee::Word value) noexcept
{
    switch (kind) {
        case Kind::number: return flow::word_of_int(ee::as_i64(value));
        case Kind::float_: return flow::word_of_real(ee::as_f64(value));
        case Kind::unsigned_:
        case Kind::symbol:
        case Kind::boolean: break;
    }
    return value;
}

size_t Pattern::key_columns() const noexcept
{
    return size_t(std::count_if(columns.begin(), columns.end(), [](const Column& c) { return c.kind == Column::key; }));
}

std::string Pattern::text() const
{
    std::string s = std::format("{} {} {} {}:", int(kind), width, consts, relation);
    for (const auto& c: columns) {
        s += std::format("{}{} ", "kcfsa"[c.kind], c.at);
    }
    for (const auto& o: code) {
        s += std::format("{}.{}(", int(o.fn), int(o.result));
        for (size_t i = 0; i < o.args.size(); i++) {
            s += std::format("{}.{},", o.args[i], int(o.kinds[i]));
        }
        s += ") ";
    }
    if (kind == test || kind == let) {
        s += std::format("-> {} {}", result, fresh);
    }
    return s;
}

std::string Cut::text() const
{
    return Pattern{.relation = relation, .columns = columns}.text();
}

namespace {

Unexpected unsupported(ee::Loc at, std::string_view what)
{
    return make_error(ErrorCode::UNSUPPORTED, "{}:{}: the circuit does not have {} yet", at.line, at.column, what);
}

class Planner {
public:
    Planner(const Rule& rule, flow::Symbols& symbols): rule_(rule), symbols_(symbols), place_(size_t(rule.vars)) {}

    Expected<std::vector<PlanStep>> run()
    {
        // An expression as an argument is a variable of its own, computed when it can be.
        for (const Literal& l: rule_.body) {
            LOGOS_TRY_VOID(no_aggregate(l));
            body_.push_back(l);
            if (l.kind != LitKind::constraint) {
                for (size_t c = 0; c < l.atom.args.size(); c++) {
                    if (l.atom.args[c]->op == ExprOp::functor) {
                        Literal let = lifted(l.atom.args[c]);
                        body_.back().atom.args[c] = let.cond->args[0];
                        body_.insert(body_.end() - 1, std::move(let));
                    }
                }
            }
        }
        done_.resize(body_.size());
        for (size_t n = 0; n < body_.size(); n++) {
            const size_t i = next();
            done_[i] = 1;
            const Literal& l = body_[i];
            if (l.kind == LitKind::constraint) {
                LOGOS_TRY_VOID(constraint(*l.cond));
                continue;
            }
            LOGOS_TRY(auto s, l.kind == LitKind::negation ? absent(l) : match(l));
            steps_.push_back(std::move(s));
        }
        // The head's expressions last: rules that differ in them alone share the rest.
        std::vector<ee::ExprPtr> args = rule_.head.args;
        for (auto& a: args) {
            if (a->op == ExprOp::functor) {
                Literal let = lifted(a);
                LOGOS_TRY_VOID(constraint(*let.cond));
                a = let.cond->args[0];
            }
        }
        LOGOS_TRY(auto h, head(args));
        steps_.push_back(std::move(h));
        return std::move(steps_);
    }

private:
    const Rule& rule_;
    flow::Symbols& symbols_;
    std::vector<Literal> body_;
    std::vector<std::optional<uint32_t>> place_;   // a variable's place in the token
    uint32_t width_{};
    std::vector<uint8_t> done_;
    std::vector<PlanStep> steps_;

    static Expected<void> no_aggregate(const Expr& e)
    {
        if (e.op == ExprOp::aggregate) {
            return unsupported(e.loc, "an aggregate");
        }
        for (const auto& a: e.args) {
            LOGOS_TRY_VOID(no_aggregate(*a));
        }
        return {};
    }
    static Expected<void> no_aggregate(const Literal& l)
    {
        if (l.cond) {
            return no_aggregate(*l.cond);
        }
        for (const auto& a: l.atom.args) {
            LOGOS_TRY_VOID(no_aggregate(*a));
        }
        return {};
    }

    // `v = e`, v a new variable.
    Literal lifted(const ee::ExprPtr& e)
    {
        auto v = std::make_shared<Expr>();
        v->op = ExprOp::var;
        v->loc = e->loc;
        v->name = e->name;
        v->kind = e->kind;
        v->var = int(place_.size());
        place_.emplace_back();
        auto eq = std::make_shared<Expr>();
        eq->op = ExprOp::functor;
        eq->loc = e->loc;
        eq->name = "=";
        eq->kind = Kind::boolean;
        eq->args = {std::move(v), e};
        Literal l;
        l.kind = LitKind::constraint;
        l.cond = std::move(eq);
        return l;
    }

    // The side of `v = e` that is a variable not yet bound, the other bound.
    std::optional<size_t> lets(const Expr& e) const
    {
        if (e.op == ExprOp::functor && e.name == "=") {
            for (size_t i = 0; i < 2; i++) {
                if (e.args[i]->op == ExprOp::var && !bound(*e.args[i]) && bound(*e.args[1 - i])) {
                    return i;
                }
            }
        }
        return std::nullopt;
    }

    // Whether two variables are one: `x = y` made one of them the other's name.
    bool one(int a, int b) const
    {
        const auto place = place_[size_t(a)];
        return a == b || (place && place == place_[size_t(b)]);
    }

    static bool is_range(const Expr& e) { return e.op == ExprOp::functor && e.name == "range"; }

    Expected<void> constraint(const Expr& e)
    {
        if (const auto side = lets(e)) {
            const auto var = size_t(e.args[*side]->var);
            const Expr& value = *e.args[1 - *side];
            if (value.op == ExprOp::var) {
                place_[var] = place_[size_t(value.var)];       // another name of it
                return {};
            }
            LOGOS_TRY(auto s, compute(Pattern::let, value));
            steps_.push_back(std::move(s));
            place_[var] = width_++;
            return {};
        }
        if (!bound(e)) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "{}:{}: no condition of the rule binds the variables here", e.loc.line,
                              e.loc.column);
        }
        if (e.op == ExprOp::functor && e.name == "=" && (is_range(*e.args[0]) || is_range(*e.args[1]))) {
            // Its values first, then those equal to the other side.
            const size_t r = is_range(*e.args[0]) ? 0 : 1;
            Literal let = lifted(e.args[r]);
            LOGOS_TRY_VOID(constraint(*let.cond));
            Expr eq = e;
            eq.args[r] = let.cond->args[0];
            return constraint(eq);
        }
        LOGOS_TRY(auto s, compute(Pattern::test, e));
        steps_.push_back(std::move(s));
        return {};
    }

    bool bound(const Expr& e) const
    {
        if (e.op == ExprOp::var) {
            return bool(place_[size_t(e.var)]);
        }
        return std::ranges::all_of(e.args, [&](const auto& a) { return bound(*a); });
    }

    // Section 6: what can be decided at once, else the match with the most columns known, as
    // written among equals.
    size_t next() const
    {
        size_t best = body_.size();
        int most = -1;
        for (size_t i = 0; i < body_.size(); i++) {
            const Literal& l = body_[i];
            if (done_[i]) {
                continue;
            }
            int known = 0;
            if (l.kind != LitKind::atom) {
                if (l.kind == LitKind::constraint ? !bound(*l.cond) && !lets(*l.cond)
                                                  : !std::ranges::all_of(l.atom.args, [&](const auto& a) { return bound(*a); })) {
                    if (best == body_.size()) {
                        best = i;            // if nothing else is left, its error names it
                    }
                    continue;
                }
                return i;
            }
            for (const auto& a: l.atom.args) {
                known += a->op != ExprOp::unnamed && bound(*a);
            }
            if (known > most) {
                most = known;
                best = i;
            }
        }
        return best;
    }

    Expected<Word> constant(const Expr& e)
    {
        if (e.kind == Kind::symbol) {
            return symbols_.intern(e.text);
        }
        ee::SymbolTable none;
        const auto v = ee::parse(e.kind, e.text, none);
        if (!v) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "{}:{}: '{}' is not a {}", e.loc.line, e.loc.column, e.text,
                              ee::to_string(e.kind));
        }
        return word_of(e.kind, *v);
    }

    // `_` in an absence binds nothing and asks nothing: bound() takes it so.
    Expected<PlanStep> absent(const Literal& l)
    {
        PlanStep s;
        Pattern& p = s.pattern;
        p.kind = Pattern::absent;
        p.width = width_;
        Cut cut{size_t(l.atom.rel_id), {}, 0};
        std::vector<std::pair<int, uint32_t>> seen;
        for (size_t c = 0; c < l.atom.args.size(); c++) {
            const Expr& a = *l.atom.args[c];
            if (a.op == ExprOp::unnamed) {
                cut.columns.push_back({Column::any});
                continue;
            }
            if (a.op == ExprOp::var) {
                const auto earlier = std::ranges::find_if(seen, [&](const auto& v) { return one(v.first, a.var); });
                if (earlier != seen.end()) {
                    cut.columns.push_back({Column::same, earlier->second});
                    continue;
                }
                const auto at = place_[size_t(a.var)];
                if (!at) {
                    return make_error(ErrorCode::INVALID_ARGUMENT, "{}:{}: '{}' is bound by no condition before it is asked for",
                                      a.loc.line, a.loc.column, a.name);
                }
                seen.emplace_back(a.var, uint32_t(c));
                p.columns.push_back({Column::key, *at});
            }
            else if (a.op == ExprOp::constant) {
                p.columns.push_back({Column::constant, uint32_t(s.consts.size())});
                LOGOS_TRY(const Word w, constant(a));
                s.consts.push_back(w);
            }
            else {
                return unsupported(a.loc, "an expression as a condition's argument");
            }
            cut.columns.push_back({Column::fresh, uint32_t(cut.width++)});
        }
        p.consts = s.consts.size();
        s.cut = std::move(cut);
        return s;
    }

    Expected<PlanStep> match(const Literal& l)
    {
        PlanStep s;
        Pattern& p = s.pattern;
        p.kind = Pattern::match;
        p.width = width_;
        p.relation = size_t(l.atom.rel_id);
        std::vector<std::pair<int, uint32_t>> seen;    // this literal's variables: their first columns
        std::vector<int> fresh;
        for (size_t c = 0; c < l.atom.args.size(); c++) {
            const Expr& a = *l.atom.args[c];
            switch (a.op) {
                case ExprOp::unnamed: p.columns.push_back({Column::any}); break;
                case ExprOp::constant: {
                    p.columns.push_back({Column::constant, uint32_t(s.consts.size())});
                    LOGOS_TRY(const Word w, constant(a));
                    s.consts.push_back(w);
                    break;
                }
                case ExprOp::var: {
                    const auto earlier = std::ranges::find_if(seen, [&](const auto& v) { return one(v.first, a.var); });
                    if (earlier != seen.end()) {
                        p.columns.push_back({Column::same, earlier->second});
                        break;
                    }
                    seen.emplace_back(a.var, uint32_t(c));
                    if (const auto at = place_[size_t(a.var)]) {
                        p.columns.push_back({Column::key, *at});
                    }
                    else {
                        p.columns.push_back({Column::fresh, width_ + uint32_t(fresh.size())});
                        fresh.push_back(a.var);
                    }
                    break;
                }
                case ExprOp::functor:
                case ExprOp::aggregate:
                case ExprOp::record: return unsupported(a.loc, "an expression as a condition's argument");
            }
        }
        p.fresh = fresh.size();
        for (const int var: fresh) {
            place_[size_t(var)] = width_++;
        }
        p.consts = s.consts.size();
        return s;
    }

    Expected<PlanStep> head(std::span<const ee::ExprPtr> args)
    {
        PlanStep s;
        Pattern& p = s.pattern;
        p.kind = Pattern::head;
        p.width = width_;
        p.relation = size_t(rule_.head.rel_id);
        for (const auto& a: args) {
            if (a->op == ExprOp::constant) {
                p.columns.push_back({Column::constant, uint32_t(s.consts.size())});
                LOGOS_TRY(const Word w, constant(*a));
                s.consts.push_back(w);
            }
            else if (a->op == ExprOp::var) {
                p.columns.push_back({Column::key, place_[size_t(a->var)].value()});
            }
            else {
                return unsupported(a->loc, "an expression in a head");
            }
        }
        p.consts = s.consts.size();
        return s;
    }

    // Registers: b', the token's values, the constants, the code's. The constants' number is
    // known at the end, so till then the code's are counted from CODE.
    static constexpr uint32_t CODE = 1u << 30;

    Expected<PlanStep> compute(Pattern::Kind kind, const Expr& e)
    {
        PlanStep s;
        Pattern& p = s.pattern;
        p.kind = kind;
        p.width = width_;
        p.fresh = kind == Pattern::let;
        LOGOS_TRY(p.result, compile(e, s, true));
        p.consts = s.consts.size();
        const auto first = uint32_t(1 + p.width + p.consts);
        const auto place = [&](uint32_t& r) { r = r >= CODE ? r - CODE + first : r; };
        for (auto& c: p.code) {
            std::ranges::for_each(c.args, place);
        }
        place(p.result);
        return s;
    }

    Expected<uint32_t> compile(const Expr& e, PlanStep& s, bool top = false)
    {
        if (e.op == ExprOp::var) {
            return 1 + *place_[size_t(e.var)];
        }
        if (e.op == ExprOp::constant) {
            LOGOS_TRY(const Word w, constant(e));
            s.consts.push_back(w);
            return uint32_t(s.pattern.width + s.consts.size());
        }
        if (e.name == "autoinc") {
            return make_error(ErrorCode::UNSUPPORTED, "{}:{}: autoinc() gives another value each time: a step could not find the "
                              "rows made with it again, to take them back", e.loc.line, e.loc.column);
        }
        const auto fn = e.op == ExprOp::functor ? function_of(e.name) : std::nullopt;
        if (!fn) {
            return unsupported(e.loc, std::format("'{}'", e.name));
        }
        if (*fn == Fn::range && !(top && s.pattern.kind == Pattern::let)) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "{}:{}: range(...) gives several values: it is allowed only as "
                              "`X = range(...)`", e.loc.line, e.loc.column);
        }
        Call c{*fn, e.kind, {}, {}};
        for (const auto& a: e.args) {
            LOGOS_TRY(const uint32_t r, compile(*a, s));
            c.args.push_back(r);
            c.kinds.push_back(a->kind);
        }
        s.pattern.code.push_back(std::move(c));
        return CODE + uint32_t(s.pattern.code.size()) - 1;
    }
};

}

Expected<std::vector<PlanStep>> plan(const Rule& rule, flow::Symbols& symbols)
{
    return Planner(rule, symbols).run();
}

}
