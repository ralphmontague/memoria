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
#include <charconv>
#include <format>
#include <map>
#include <set>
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
    std::string s = std::format("{} {} {}+{} {}:", int(kind), width, consts, others, relation);
    for (const auto& c: columns) {
        s += std::format("{}{} ", "kcfsa"[c.kind], c.at);
    }
    for (const auto& o: code) {
        s += std::format("{}.{}(", int(o.fn), int(o.result));
        if (o.fn == Fn::outside) {
            s += std::format("{}:", o.outside);
        }
        for (size_t i = 0; i < o.args.size(); i++) {
            s += std::format("{}.{},", o.args[i], int(o.kinds[i]));
        }
        s += ") ";
    }
    s += keep ? std::format("? {} ->", *keep) : "->";
    for (const uint32_t c: computed) {
        s += std::format(" {}", c);
    }
    return s;
}

std::string Pattern::text(const Names& names) const
{
    std::string s = std::format("{} {} {}+{} {}:", "maih"[kind], width, consts, others, reads() || kind == head ? names.relation(relation) : "");
    for (const auto& c: columns) {
        s += std::format("{}{} ", "kcfsa"[c.kind], c.at);
    }
    for (const auto& o: code) {
        s += std::format("{}.{}(", name_of(o.fn), ee::to_string(o.result));
        if (o.fn == Fn::outside) {
            s += names.function(o.outside) + ":";
        }
        for (size_t i = 0; i < o.args.size(); i++) {
            s += std::format("{}.{},", o.args[i], ee::to_string(o.kinds[i]));
        }
        s += ") ";
    }
    s += keep ? std::format("? {} ->", *keep) : "->";
    for (const uint32_t c: computed) {
        s += std::format(" {}", c);
    }
    return s;
}

std::string text_by(const Aggregate& a, const Names& names)
{
    std::string s;
    for (size_t at = 0; at < a.text.size();) {
        const size_t mark = std::min(a.text.find('#', at), a.text.size());
        s.append(a.text, at, mark - at);
        if (mark == a.text.size()) {
            break;
        }
        size_t number = 0;
        const char* const from = a.text.data() + mark + 2;
        const char* const to = std::from_chars(from, a.text.data() + a.text.size(), number).ptr;
        s += a.text[mark + 1] == 'r' ? names.outside(number) : names.function(uint32_t(number));
        at = size_t(to - a.text.data());
    }
    return s;
}

std::string Cut::text() const
{
    return Pattern{.relation = relation, .columns = columns}.text() + (at_once ? " now" : "");
}

namespace {

Unexpected unsupported(ee::Loc at, std::string_view what)
{
    return make_error(ErrorCode::UNSUPPORTED, "{}:{}: the circuit does not have {} yet", at.line, at.column, what);
}

class Planner {
public:
    Planner(const Rule& rule, flow::Symbols& symbols, const Relations& relations):
        rule_(rule), symbols_(symbols), relations_(relations), place_(size_t(rule.vars))
    {}

    Expected<std::vector<PlanStep>> run()
    {
        // An aggregate, and an expression as an argument, is a variable of its own, computed when
        // it can be.
        for (const Literal& l: rule_.body) {
            Literal own = l;
            if (l.kind == LitKind::constraint) {
                const Expr& e = *l.cond;
                if (e.op == ExprOp::functor && e.name == "=") {
                    const size_t side = e.args[0]->op == ExprOp::aggregate ? 0 : 1;
                    const auto& v = e.args[1 - side];
                    if (e.args[side]->op == ExprOp::aggregate && (v->op == ExprOp::var || v->op == ExprOp::unnamed)) {
                        value_of(e.args[side], v);
                        continue;
                    }
                }
                own.cond = without_aggregates(l.cond);
            }
            else {
                for (auto& a: own.atom.args) {
                    a = without_aggregates(a);
                    if (a->op == ExprOp::functor) {
                        Literal let = lifted(a);
                        a = let.cond->args[0];
                        body_.push_back({std::move(let), nullptr, {}});
                    }
                }
            }
            body_.push_back({std::move(own), nullptr, {}});
        }
        done_.resize(body_.size());
        for (size_t n = 0; n < body_.size(); n++) {
            const size_t i = next();
            done_[i] = 1;
            if (body_[i].aggregate) {
                LOGOS_TRY_VOID(aggregate(body_[i]));
                continue;
            }
            const Literal& l = body_[i].literal;
            if (l.kind == LitKind::constraint) {
                LOGOS_TRY_VOID(constraint(*l.cond));
                continue;
            }
            LOGOS_TRY(auto s, l.kind == LitKind::negation ? absent(l) : match(l));
            steps_.push_back(std::move(s));
        }
        std::vector<ee::ExprPtr> args = rule_.head.args;
        for (auto& a: args) {
            if (is_range(*a)) {
                Literal let = lifted(a);
                LOGOS_TRY_VOID(constraint(*let.cond));
                a = let.cond->args[0];
            }
        }
        LOGOS_TRY(auto h, head(args));
        steps_.push_back(std::move(h));
        for (auto& p: steps_) {
            seal(p);
        }
        return std::move(steps_);
    }

private:
    const Rule& rule_;
    flow::Symbols& symbols_;
    const Relations& relations_;
    struct Part {
        Literal literal;
        ee::ExprPtr aggregate;                     // in place of a literal: its values, a
        std::vector<ee::ExprPtr> values;           // variable or `_` each
    };
    std::vector<Part> body_;
    std::vector<std::optional<uint32_t>> place_;   // a variable's place in the token
    uint32_t width_{};
    std::vector<uint8_t> done_;
    std::vector<PlanStep> steps_;

    ee::ExprPtr variable(const Expr& e)
    {
        auto v = std::make_shared<Expr>();
        v->op = ExprOp::var;
        v->loc = e.loc;
        v->name = e.name;
        v->kind = e.kind;
        v->var = int(place_.size());
        place_.emplace_back();
        return v;
    }

    void value_of(const ee::ExprPtr& aggregate, ee::ExprPtr v)
    {
        Part p{{}, aggregate, {std::move(v)}};
        for (const int w: aggregate->witnesses) {
            auto x = std::make_shared<Expr>();
            x->loc = aggregate->loc;
            // `Y = min Z + Y : {..}`: outside, Y is the aggregate's value.
            x->op = p.values[0]->op == ExprOp::var && p.values[0]->var == w ? ExprOp::unnamed : ExprOp::var;
            x->var = w;
            p.values.push_back(std::move(x));
        }
        body_.push_back(std::move(p));
    }

    // The expression with a variable in place of each aggregate.
    ee::ExprPtr without_aggregates(const ee::ExprPtr& e)
    {
        if (e->op == ExprOp::aggregate) {
            auto v = variable(*e);
            value_of(e, v);
            return v;
        }
        auto own = std::make_shared<Expr>(*e);
        for (auto& a: own->args) {
            a = without_aggregates(a);
        }
        return own;
    }

    static void variables(const Expr& e, std::set<int>& out)
    {
        if (e.op == ExprOp::var) {
            out.insert(e.var);
        }
        for (const auto& a: e.args) {
            variables(*a, out);
        }
        for (const auto& l: e.body) {
            for (const auto& a: l.atom.args) {
                variables(*a, out);
            }
            if (l.cond) {
                variables(*l.cond, out);
            }
        }
    }

    // Whether the variables of the rule that the aggregate reads are bound.
    bool ready(const Expr& aggregate) const
    {
        std::set<int> all;
        variables(aggregate, all);
        return std::ranges::all_of(all, [&](int v) {
            return std::ranges::find(aggregate.locals, v) != aggregate.locals.end() || place_[size_t(v)];
        });
    }

    Expected<void> aggregate(const Part& part);

    // `v = e`, v a new variable.
    Literal lifted(const ee::ExprPtr& e)
    {
        auto v = variable(*e);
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
            PlanStep& s = open(is_range(value));
            LOGOS_TRY(const uint32_t v, compile(value, s, true));
            s.pattern.computed.push_back(v);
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
        PlanStep& s = open(false);
        LOGOS_TRY(const uint32_t v, compile(e, s));
        if (s.pattern.keep) {
            s.pattern.code.push_back(Call{Fn::both, Kind::boolean, {*s.pattern.keep, v}, {Kind::boolean, Kind::boolean}});
            s.pattern.keep = CODE + uint32_t(s.pattern.code.size()) - 1;
        }
        else {
            s.pattern.keep = v;
        }
        return {};
    }

    // The step that takes in what is computed next: the last, if it is a match or computes
    // too. `alone`: one that nothing follows in (a range).
    PlanStep& open(bool alone)
    {
        if (!steps_.empty() && !alone) {
            PlanStep& s = steps_.back();
            const bool ranged = !s.pattern.code.empty() && s.pattern.code.back().fn == Fn::range;
            if ((s.pattern.kind == Pattern::match || s.pattern.kind == Pattern::compute) && !ranged) {
                return s;
            }
        }
        PlanStep s;
        s.pattern.kind = Pattern::compute;
        s.pattern.width = width_;
        steps_.push_back(std::move(s));
        return steps_.back();
    }

    bool bound(const Expr& e) const
    {
        if (e.op == ExprOp::var) {
            return bool(place_[size_t(e.var)]);
        }
        return std::ranges::all_of(e.args, [&](const auto& a) { return bound(*a); });
    }

    // Section 6: what can be decided at once, else the match with the most columns known, as
    // written among equals, else an aggregate.
    size_t next() const
    {
        size_t best = body_.size();
        int most = -1;
        bool last = false;                  // `best` is an aggregate
        for (size_t i = 0; i < body_.size(); i++) {
            const Literal& l = body_[i].literal;
            if (done_[i]) {
                continue;
            }
            if (body_[i].aggregate) {
                if (most < 0 && (best == body_.size() || !last) && ready(*body_[i].aggregate)) {
                    best = i;               // after all the matches: the fewest groups are asked for
                    last = true;
                }
                continue;
            }
            if (l.atom.first) {
                return i;
            }
            if (l.kind == LitKind::negation && l.atom.last) {
                best = best == body_.size() ? i : best;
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
        return best < body_.size() ? best : size_t(std::ranges::find(done_, 0) - done_.begin());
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
        Cut cut{relation_by(l.atom.rel_id, relations_), {}, 0};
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
        cut.at_once = l.atom.at_once;
        s.cut = std::move(cut);
        return s;
    }

    Expected<PlanStep> match(const Literal& l)
    {
        PlanStep s;
        Pattern& p = s.pattern;
        p.kind = Pattern::match;
        p.width = width_;
        p.relation = relation_by(l.atom.rel_id, relations_);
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
        p.relation = relation_by(rule_.head.rel_id, relations_);
        for (const auto& a: args) {
            if (a->op == ExprOp::constant) {
                p.columns.push_back({Column::constant, uint32_t(s.consts.size())});
                LOGOS_TRY(const Word w, constant(*a));
                s.consts.push_back(w);
            }
            else if (a->op == ExprOp::var) {
                p.columns.push_back({Column::key, place_[size_t(a->var)].value()});
            }
        }
        p.consts = s.consts.size();
        // Its expressions' values are in no token.
        for (size_t c = 0; c < args.size(); c++) {
            if (args[c]->op == ExprOp::functor) {
                LOGOS_TRY(const uint32_t v, compile(*args[c], s));
                p.columns.insert(p.columns.begin() + ptrdiff_t(c), {Column::fresh, uint32_t(p.computed.size())});
                p.computed.push_back(v);
            }
        }
        return s;
    }

    // Until a step is sealed its registers are the values' places, the constants of its code from
    // CONST on, the calls from CODE on: how many there are of each is known at the end.
    static constexpr uint32_t CONST = 1u << 29, CODE = 1u << 30;

    static void seal(PlanStep& s)
    {
        Pattern& p = s.pattern;
        const auto values = uint32_t(p.values()), others = uint32_t(p.others);
        const std::vector<uint32_t> computed = p.computed;
        const auto place = [&](uint32_t r) {
            while (r < CONST && r >= values) {
                r = computed[r - values];               // a value computed in this step
            }
            return r >= CODE ? r - CODE + 1 + values + others : r >= CONST ? r - CONST + 1 + values : r + 1;
        };
        for (auto& c: p.code) {
            std::ranges::transform(c.args, c.args.begin(), place);
        }
        std::ranges::transform(p.computed, p.computed.begin(), place);
        if (p.keep) {
            p.keep = place(*p.keep);
        }
    }

    Expected<uint32_t> compile(const Expr& e, PlanStep& s, bool top = false)
    {
        if (e.op == ExprOp::var) {
            return *place_[size_t(e.var)];
        }
        if (e.op == ExprOp::constant) {
            LOGOS_TRY(const Word w, constant(e));
            s.consts.push_back(w);
            return CONST + uint32_t(s.pattern.others++);
        }
        if (e.name == "autoinc") {
            return make_error(ErrorCode::UNSUPPORTED, "{}:{}: autoinc() gives another value each time: a step could not find the "
                              "rows made with it again, to take them back", e.loc.line, e.loc.column);
        }
        const auto fn = e.op == ExprOp::functor ? function_of(e.name) : std::nullopt;
        if (!fn) {
            return unsupported(e.loc, std::format("'{}'", e.name));
        }
        if (*fn == Fn::range && !top) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "{}:{}: range(...) gives several values: it is allowed only as "
                              "`X = range(...)`", e.loc.line, e.loc.column);
        }
        Call c{*fn, e.kind, {}, {}};
        c.outside = *fn == Fn::outside ? uint32_t(e.value) : 0;
        for (const auto& a: e.args) {
            LOGOS_TRY(const uint32_t r, compile(*a, s));
            c.args.push_back(r);
            c.kinds.push_back(a->kind);
        }
        s.pattern.code.push_back(std::move(c));
        return CODE + uint32_t(s.pattern.code.size()) - 1;
    }
};

// An aggregate as a rule of its own (section 5): its variables renumbered in the order they are
// met, the rule's among them and the constants made its group.
class Apart {
public:
    explicit Apart(const Expr& e): e_(e) {}

    struct Asked {               // a column of the group: the rule's variable, or a constant
        int var;
        const Expr* constant;
    };

    std::shared_ptr<Aggregate> run()
    {
        auto a = std::make_shared<Aggregate>();
        a->fn = e_.name == "count" ? AggFn::count : e_.name == "sum" ? AggFn::sum : e_.name == "mean" ? AggFn::mean
              : e_.name == "min" ? AggFn::min : e_.name == "max" ? AggFn::max : AggFn::pick;
        text_ = e_.name + " ";
        locals_ = {e_.locals.begin(), e_.locals.end()};
        Rule& r = a->rule;
        ee::ExprPtr target;
        if (a->fn != AggFn::count) {
            target = copy(*e_.args.at(0));
            a->target = target->kind;
        }
        r.body = copy(e_.body);
        std::vector<ee::ExprPtr> witnesses;
        for (const int w: e_.witnesses) {
            const auto& x = own(w, find_kind(w));
            text_ += std::format("w{} ", x->var);
            a->witnesses.push_back(x->kind);
            witnesses.push_back(x);
        }
        r.loc = r.head.loc = e_.loc;
        r.head.args = group_;
        for (const auto& g: group_) {
            a->group.push_back(g->kind);
            text_ += std::format("g{}.{} ", g->var, int(g->kind));
        }
        if (target) {
            r.head.args.push_back(target);
        }
        r.head.args.insert(r.head.args.end(), witnesses.begin(), witnesses.end());
        Literal asked;
        asked.kind = LitKind::atom;
        asked.atom.loc = e_.loc;
        asked.atom.args = group_;
        r.body.insert(r.body.begin(), std::move(asked));
        r.vars = next_;
        if (a->draws()) {
            // The number is in no row: only who asks has it.
            const Expr& by = *e_.args.at(1);
            const auto x = own(by.var, by.kind);
            a->group.push_back(x->kind);
            a->bare.loc = a->bare.head.loc = e_.loc;
            a->bare.head.args = r.body[0].atom.args;
            a->bare.body = {r.body[0]};
            a->bare.body[0].atom.args = group_;
            a->bare.vars = next_;
        }
        a->text = std::move(text_);
        return a;
    }

    std::vector<Asked> asked;

private:
    const Expr& e_;
    std::set<int> locals_;
    std::map<int, ee::ExprPtr> own_;
    std::vector<ee::ExprPtr> group_;
    int next_{};
    std::string text_;

    ee::ExprPtr fresh(Kind kind, ee::Loc loc)
    {
        auto v = std::make_shared<Expr>();
        v->op = ExprOp::var;
        v->loc = loc;
        v->kind = kind;
        v->var = next_++;
        return v;
    }

    const ee::ExprPtr& own(int var, Kind kind)
    {
        auto [it, added] = own_.emplace(var, nullptr);
        if (added) {
            it->second = fresh(kind, e_.loc);
            if (!locals_.contains(var)) {
                group_.push_back(it->second);
                asked.push_back({var, nullptr});
            }
        }
        return it->second;
    }

    Kind find_kind(int var) const
    {
        const auto it = own_.find(var);
        return it == own_.end() ? Kind::number : it->second->kind;
    }

    ee::ExprPtr copy(const Expr& e)
    {
        if (e.op == ExprOp::var) {
            const auto& v = own(e.var, e.kind);
            text_ += std::format("v{}.{} ", v->var, int(v->kind));
            return v;
        }
        if (e.op == ExprOp::constant) {
            auto v = fresh(e.kind, e.loc);
            group_.push_back(v);
            asked.push_back({-1, &e});
            text_ += std::format("v{}.{} ", v->var, int(v->kind));
            return v;
        }
        auto x = std::make_shared<Expr>(e);
        text_ += std::format("{} {}.{}(", e.op == ExprOp::unnamed ? "_" : e.name, int(e.op), int(e.kind));
        if (e.name == "@outside") {
            text_ += std::format("#f{}:", e.value);
        }
        for (auto& a: x->args) {
            a = copy(*a);
        }
        if (e.op == ExprOp::aggregate) {
            x->body = copy(e.body);
            x->locals.clear();
            for (const int l: e.locals) {
                if (const auto it = own_.find(l); it != own_.end()) {
                    x->locals.push_back(it->second->var);
                }
            }
            x->witnesses.clear();
            for (const int w: e.witnesses) {
                x->witnesses.push_back(own_.at(w)->var);
                text_ += std::format("w{} ", own_.at(w)->var);
            }
        }
        text_ += ") ";
        return x;
    }

    std::vector<Literal> copy(const std::vector<Literal>& body)
    {
        std::vector<Literal> out;
        for (const Literal& l: body) {
            Literal x = l;
            if (l.kind == LitKind::constraint) {
                x.cond = copy(*l.cond);
                text_ += ", ";
            }
            else {
                text_ += std::format("{} #r{}(", int(l.kind), l.atom.rel_id);
                for (auto& a: x.atom.args) {
                    a = copy(*a);
                }
                text_ += "), ";
            }
            out.push_back(std::move(x));
        }
        return out;
    }
};

Expected<void> Planner::aggregate(const Part& part)
{
    const Expr& e = *part.aggregate;
    if (!ready(e)) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "{}:{}: no condition of the rule binds the variables that the aggregate reads",
                          e.loc.line, e.loc.column);
    }
    Apart apart(e);
    const auto a = apart.run();
    // What its own rule has that the circuit does not is said before anything is changed.
    LOGOS_TRY(auto own, plan(a->rule, symbols_, relations_));
    (void)own;

    PlanStep ask, value;
    ask.pattern.kind = Pattern::head;
    value.pattern.kind = Pattern::match;
    ask.aggregate = value.aggregate = a;
    ask.aside = true;
    for (PlanStep* s: {&ask, &value}) {
        s->pattern.width = width_;
        std::map<uint32_t, uint32_t> seen;
        for (uint32_t c = 0; c < apart.asked.size(); c++) {
            const auto& g = apart.asked[c];
            if (g.constant) {
                s->pattern.columns.push_back({Column::constant, uint32_t(s->consts.size())});
                LOGOS_TRY(const Word w, constant(*g.constant));
                s->consts.push_back(w);
                continue;
            }
            const uint32_t at = *place_[size_t(g.var)];
            const auto [earlier, first] = seen.emplace(at, c);
            if (first || s == &ask) {
                s->pattern.columns.push_back({Column::key, at});
            }
            else {
                s->pattern.columns.push_back({Column::same, earlier->second});
            }
        }
        s->pattern.consts = s->consts.size();
    }
    std::vector<int> fresh;
    const size_t group = apart.asked.size();
    for (uint32_t i = 0; i < part.values.size(); i++) {
        const Expr& v = *part.values[i];
        // A witness that something binds already is not asked for.
        if (v.op == ExprOp::unnamed || (i > 0 && (place_[size_t(v.var)] || std::ranges::find(fresh, v.var) != fresh.end()))) {
            value.pattern.columns.push_back({Column::any});
            continue;
        }
        if (const auto at = place_[size_t(v.var)]) {
            std::optional<uint32_t> earlier;
            for (uint32_t c = 0; c < group; c++) {
                if (value.pattern.columns[c].kind == Column::key && value.pattern.columns[c].at == *at) {
                    earlier = c;
                }
            }
            value.pattern.columns.push_back(earlier ? Column{Column::same, *earlier} : Column{Column::key, *at});
            continue;
        }
        value.pattern.columns.push_back({Column::fresh, width_ + uint32_t(fresh.size())});
        fresh.push_back(v.var);
    }
    value.pattern.fresh = fresh.size();
    steps_.push_back(std::move(ask));
    steps_.push_back(std::move(value));
    for (const int v: fresh) {
        place_[size_t(v)] = width_++;
    }
    return {};
}

}

Expected<std::vector<PlanStep>> plan(const Rule& rule, flow::Symbols& symbols, const Relations& relations)
{
    return Planner(rule, symbols, relations).run();
}

}
