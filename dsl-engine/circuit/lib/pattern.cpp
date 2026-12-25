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
using flow::Op;
using flow::SelectOp;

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
        s += std::format("{}({},{}) ", int(o.op), o.a, o.b);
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
    Planner(const Rule& rule, flow::Symbols& symbols):
        rule_(rule), symbols_(symbols), place_(size_t(rule.vars)), done_(rule.body.size())
    {}

    Expected<std::vector<PlanStep>> run()
    {
        for (size_t n = 0; n < rule_.body.size(); n++) {
            const size_t i = next();
            done_[i] = 1;
            const Literal& l = rule_.body[i];
            LOGOS_TRY(auto s, l.kind == LitKind::constraint ? test(*l.cond) : l.kind == LitKind::negation ? absent(l) : match(l));
            steps_.push_back(std::move(s));
        }
        LOGOS_TRY(auto h, head());
        steps_.push_back(std::move(h));
        return std::move(steps_);
    }

private:
    const Rule& rule_;
    flow::Symbols& symbols_;
    std::vector<std::optional<uint32_t>> place_;   // a variable's place in the token
    uint32_t width_{};
    std::vector<uint8_t> done_;
    std::vector<PlanStep> steps_;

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
        size_t best = rule_.body.size();
        int most = -1;
        for (size_t i = 0; i < rule_.body.size(); i++) {
            const Literal& l = rule_.body[i];
            if (done_[i]) {
                continue;
            }
            int known = 0;
            if (l.kind != LitKind::atom) {
                if (l.kind == LitKind::constraint ? !bound(*l.cond)
                                                  : !std::ranges::all_of(l.atom.args, [&](const auto& a) { return bound(*a); })) {
                    if (best == rule_.body.size()) {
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
                const auto earlier = std::ranges::find(seen, a.var, &std::pair<int, uint32_t>::first);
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
                    const auto earlier = std::ranges::find(seen, a.var, &std::pair<int, uint32_t>::first);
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

    Expected<PlanStep> head()
    {
        PlanStep s;
        Pattern& p = s.pattern;
        p.kind = Pattern::head;
        p.width = width_;
        p.relation = size_t(rule_.head.rel_id);
        for (const auto& a: rule_.head.args) {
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

    Expected<PlanStep> test(const Expr& e)
    {
        if (!bound(e)) {
            return unsupported(e.loc, "a condition that binds a variable");
        }
        PlanStep s;
        Pattern& p = s.pattern;
        p.kind = Pattern::test;
        p.width = width_;
        LOGOS_TRY(const uint32_t keep, compile(e, s));
        p.consts = s.consts.size();
        const auto first = uint32_t(1 + p.width + p.consts);
        for (auto& o: p.code) {
            o.a = o.a >= CODE ? o.a - CODE + first : o.a;
            o.b = o.b >= CODE ? o.b - CODE + first : o.b;
        }
        if (keep != CODE + p.code.size() - 1) {
            return make_error(ErrorCode::INTERNAL, "a test's value is not its last operation's");
        }
        return s;
    }

    Expected<uint32_t> compile(const Expr& e, PlanStep& s)
    {
        if (e.op == ExprOp::var) {
            return 1 + *place_[size_t(e.var)];
        }
        if (e.op == ExprOp::constant) {
            LOGOS_TRY(const Word w, constant(e));
            s.consts.push_back(w);
            return uint32_t(s.pattern.width + s.consts.size());
        }
        if (e.op != ExprOp::functor || e.args.size() != 2) {
            return unsupported(e.loc, std::format("'{}'", e.name));
        }
        const Kind k = e.args[0]->kind;
        const bool ordered = k == Kind::number || k == Kind::unsigned_ || k == Kind::float_;
        std::optional<Op> op;
        bool swap = false;
        if (e.name == "=") op = Op::eq;
        else if (e.name == "!=") op = Op::ne;
        else if (ordered && (e.name == "<" || e.name == ">")) { op = Op::lt; swap = e.name == ">"; }
        else if (ordered && (e.name == "<=" || e.name == ">=")) { op = Op::le; swap = e.name == ">="; }
        else if (k == Kind::number || k == Kind::float_) {
            const bool f = k == Kind::float_;
            if (e.name == "+") op = f ? Op::fadd : Op::iadd;
            else if (e.name == "-") op = f ? Op::fsub : Op::isub;
            else if (e.name == "*") op = f ? Op::fmul : Op::imul;
        }
        if (!op) {
            return unsupported(e.loc, std::format("'{}' of a {}", e.name, ee::to_string(k)));
        }
        LOGOS_TRY(const uint32_t a, compile(*e.args[0], s));
        LOGOS_TRY(const uint32_t b, compile(*e.args[1], s));
        s.pattern.code.push_back(swap ? SelectOp{*op, b, a} : SelectOp{*op, a, b});
        return CODE + uint32_t(s.pattern.code.size()) - 1;
    }
};

}

Expected<std::vector<PlanStep>> plan(const Rule& rule, flow::Symbols& symbols)
{
    return Planner(rule, symbols).run();
}

}
