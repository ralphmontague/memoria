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

#include "program_query.hpp"

#include "scalar_ops.hpp"

#include "../front/dl_state.hpp"

#include <algorithm>
#include <format>
#include <map>
#include <ranges>
#include <set>

namespace memoria::sql {

using namespace ee;

namespace {

// Nesting of relations past which a program keeps its own engine: a plan as deep would be.
constexpr int MaxDepth = 64;
// A variable's value is written where it is used while it is no larger than that; a larger one is computed once.
constexpr int SmallValue = 8;

const std::map<std::string, DlFn, std::less<>>& functors()
{
    static const std::map<std::string, DlFn, std::less<>> m{
        {"+", DlFn::add}, {"-", DlFn::sub}, {"*", DlFn::mul}, {"/", DlFn::div}, {"%", DlFn::mod}, {"^", DlFn::pow},
        {"min", DlFn::min}, {"max", DlFn::max}, {"neg", DlFn::neg},
        {"band", DlFn::band}, {"bor", DlFn::bor}, {"bxor", DlFn::bxor}, {"bshl", DlFn::bshl}, {"bshr", DlFn::bshr},
        {"bshru", DlFn::bshru}, {"bnot", DlFn::bnot},
        {"land", DlFn::land}, {"lor", DlFn::lor}, {"lxor", DlFn::lxor}, {"lnot", DlFn::lnot},
        {"cat", DlFn::cat}, {"strlen", DlFn::strlen}, {"substr", DlFn::substr},
        {"to_number", DlFn::to_number}, {"to_string", DlFn::to_string}, {"to_unsigned", DlFn::to_unsigned},
        {"to_float", DlFn::to_float}, {"match", DlFn::match}, {"contains", DlFn::contains},
        {"true", DlFn::true_}, {"false", DlFn::false_}, {"not", DlFn::not_}, {"bits", DlFn::bits}, {"lot", DlFn::lot},
        {"@pack", DlFn::pack}, {"@rf", DlFn::rec_field}, {"ord", DlFn::ord}, {"autoinc", DlFn::autoinc},
        {"path", DlFn::path}, {"steps", DlFn::steps}, {"len", DlFn::len}, {"up", DlFn::up}, {"common", DlFn::common},
    };
    return m;
}

const std::map<std::string, Fn, std::less<>>& comparisons()
{
    static const std::map<std::string, Fn, std::less<>> m{
        {"=", Fn::eq}, {"!=", Fn::ne}, {"<", Fn::lt}, {"<=", Fn::le}, {">", Fn::gt}, {">=", Fn::ge}};
    return m;
}

// Functors that have a value for all arguments that have one.
// (A record's field is there: a pattern says first that the record is not nil.)
bool total(DlFn f) noexcept
{
    switch (f) {
        case DlFn::div: case DlFn::mod: case DlFn::to_number: case DlFn::to_unsigned: case DlFn::to_float: case DlFn::match: case DlFn::bits:
        case DlFn::lot: case DlFn::path: case DlFn::steps: case DlFn::len: case DlFn::up: case DlFn::common: return false;
        default: return true;
    }
}

// ---- which programs

// An aggregate that may be written twice, for each row outside and for all of them. Those within it are then written four times,
// and so on: no further than this.
constexpr int TwiceWithin = 3;

// `within`: so many aggregates.
void each_atom(const ExprPtr& e, const std::function<void(const Atom&)>& f, int within);

void each_atom(const std::vector<Literal>& body, const std::function<void(const Atom&)>& f, int within = 0)
{
    for (const Literal& l: body) {
        if (l.kind == LitKind::constraint) {
            each_atom(l.cond, f, within);
            continue;
        }
        f(l.atom);
        for (const auto& a: l.atom.args) each_atom(a, f, within);
    }
}

bool is_grouped(const ee::Expr& e);

void each_atom(const ExprPtr& e, const std::function<void(const Atom&)>& f, int within)
{
    if (!e) return;
    for (const auto& a: e->args) each_atom(a, f, within);
    if (e->op != ExprOp::aggregate) return;
    each_atom(e->body, f, within + 1);
    if (within < TwiceWithin && is_grouped(*e)) each_atom(e->body, f, within + 1);
}

// Whether every number has a quotient and a remainder by it.
bool divides(const SExpr& by)
{
    if (by->get_kind() != BK::constant) return false;
    const Value v = by->get_val();
    return is_float(v.type) || (v.i != 0 && v.i != -1);
}

bool is_range(const ExprPtr& e) { return e->op == ExprOp::functor && e->name == "range"; }

// ---- variables

void needed(const ee::Expr& e, std::set<int>& r);

void needed(const std::vector<Literal>& body, std::set<int>& r)
{
    for (const Literal& l: body) {
        if (l.kind == LitKind::constraint) needed(*l.cond, r);
        else for (const auto& a: l.atom.args) needed(*a, r);
    }
}

// The variables that `e` needs bound: of an aggregate those from outside.
void needed(const ee::Expr& e, std::set<int>& r)
{
    if (e.op == ExprOp::var) {
        r.insert(e.var);
        return;
    }
    if (e.op == ExprOp::aggregate) {
        std::set<int> inner;
        for (const auto& a: e.args) needed(*a, inner);
        needed(e.body, inner);
        for (const int l: e.locals) inner.erase(l);
        r.insert(inner.begin(), inner.end());
        return;
    }
    for (const auto& a: e.args) needed(*a, r);
}

}

namespace {

// Whether an atom of the body gives the variable a value.
bool gives(const std::vector<Literal>& body, int var)
{
    return std::ranges::any_of(body, [&](const Literal& l) {
        return l.kind == LitKind::atom && std::ranges::any_of(l.atom.args, [&](const ExprPtr& a) { return a->op == ExprOp::var && a->var == var; });
    });
}

// An aggregate that is asked for values of variables from outside, all of which its own atoms give: it has a value for a group
// of their rows.
bool is_grouped(const ee::Expr& e)
{
    if (e.op != ExprOp::aggregate) return false;
    std::set<int> vars;
    needed(e, vars);
    return !vars.empty() && std::ranges::all_of(vars, [&](int v) { return gives(e.body, v); });
}

}

// A value being written: its node, how large it is, and whether it may have none (NULL), which drops the row.
struct ProgramQuery::Written {
    SExpr e;
    int size{1};
    bool partial{};
    bool counts{};              // another value each time it is computed
};

// A body being written: its FROM's units, its conditions, its variables' values over the units' columns.
struct ProgramQuery::Body {
    std::vector<SUnit> units;
    std::vector<SExpr> conds;
    std::vector<SExpr> values;                   // what has to have a value
    int width{};
    std::map<int, Written> home;
    bool distinct{};                             // equal rows of a table count once: of an aggregate

    int add(RExpr plan, int columns)
    {
        const int lo = width;
        width += columns;
        units.push_back(SUnit{std::move(plan), lo, width});
        return lo;
    }
};

ProgramQuery::ProgramQuery(StoreAccess& st, const Analysed& a, std::vector<int> reads, std::vector<Input> inputs, Ops ops)
    : st_(st), a_(a), reads_(std::move(reads)), inputs_(std::move(inputs)), ops_(std::move(ops))
{
    rules_.resize(a_.program.rels.size());
    for (const Rule& r: a_.program.rules) rules_[size_t(r.head.rel_id)].push_back(&r);
}

std::optional<std::vector<int>> ProgramQuery::reads(const Analysed& a, int output, const std::set<int>& inputs)
{
    const ee::Program& p = a.program;
    std::vector<int> reads(p.rels.size()), depth(p.rels.size());
    std::vector<bool> wanted(p.rels.size());
    wanted[size_t(output)] = true;
    std::vector<std::vector<const Rule*>> rules(p.rels.size());
    for (const Rule& r: p.rules) rules[size_t(r.head.rel_id)].push_back(&r);
    for (const auto& s: a.strata | std::views::reverse) {
        const auto of = [&](int rel) { return std::ranges::contains(s.rels, rel); };
        if (s.recursive && std::ranges::any_of(s.rels, [&](int rel) { return wanted[size_t(rel)]; })) {
            // Each of them rests on all.
            int deepest = 0;
            for (const int rel: s.rels) deepest = std::max(deepest, depth[size_t(rel)]);
            for (const int rel: s.rels) {
                wanted[size_t(rel)] = true;
                depth[size_t(rel)] = deepest;
            }
        }
        for (const int rel: s.rels) {
            if (!wanted[size_t(rel)]) continue;
            const RelDecl& d = p.rels[size_t(rel)];
            if (inputs.contains(rel) && rules[size_t(rel)].empty()) continue;
            if (depth[size_t(rel)] > MaxDepth) return std::nullopt;
            for (const Rule* r: rules[size_t(rel)]) {
                const auto read = [&](const Atom& x) {
                    wanted[size_t(x.rel_id)] = true;
                    reads[size_t(x.rel_id)]++;
                    if (s.recursive && of(x.rel_id)) return;
                    depth[size_t(x.rel_id)] = std::max(depth[size_t(x.rel_id)], depth[size_t(rel)] + 1);
                };
                each_atom(r->body, read);
                for (const auto& x: r->head.args) each_atom(x, read, 0);
            }
        }
    }
    return reads;
}

// ---- values

SqlType ProgramQuery::type_of(Kind k) noexcept
{
    switch (k) {
        case Kind::unsigned_: return SqlType{TypeId::ubigint};
        case Kind::float_: return SqlType{TypeId::float8};
        case Kind::symbol: return SqlType{TypeId::text};
        case Kind::boolean: return SqlType{TypeId::boolean};
        default: return SqlType{TypeId::int8};
    }
}

SExpr ProgramQuery::dl(DlFn f, SqlType t, std::vector<SExpr> args)
{
    auto e = mk(BK::dl, t);
    e->set_dl(f);
    e->set_args(std::move(args));
    set_key(*e);
    return e;
}

// A text that is compared by its bytes, whatever collation its column has: a program's strings are what they are made of.
static SExpr by_bytes(SExpr e)
{
    if (!is_string(e->get_type().id) || e->get_type().coll == 0) return e;
    auto c = clone(e);
    c->set_type_coll(0);
    c->set_coll_how(CollExplicit);
    c->set_coll_set(true);
    set_key(*c);
    return c;
}

// The value as functors have it: an int8, a ubigint, a float8 that is no -0, or a text.
Expected<SExpr> ProgramQuery::word(SExpr e)
{
    const TypeId t = e->get_type().id;
    if (!datalog_domain(t).empty()) {
        const SqlType to{*datalog_kind(t) == Kind::symbol ? TypeId::text : TypeId::int8};
        return dl(DlFn::word, to, {std::move(e)});
    }
    if (is_integer(t) && t != TypeId::int8) return ops_.coerce(std::move(e), SqlType{TypeId::int8});
    if (is_float(t)) return e->get_kind() == BK::dl || e->get_kind() == BK::constant ? e : dl(DlFn::word, SqlType{TypeId::float8}, {std::move(e)});
    if (t == TypeId::varchar) return ops_.coerce(std::move(e), SqlType{TypeId::text});
    return by_bytes(std::move(e));
}

// A word, or a value of the type already, as a value of it.
Expected<SExpr> ProgramQuery::typed(SExpr e, SqlType to)
{
    const SqlType from = e->get_type();
    if (from.id == to.id) return e;
    if (e->get_kind() == BK::constant && !datalog_domain(to.id).empty()) {
        LOGOS_TRY(const Value v, from_datalog(to.id, e->get_val()));
        return constant(v, to);
    }
    if (!datalog_domain(to.id).empty()) return dl(DlFn::value, to, {std::move(e)});
    LOGOS_TRY(e, word(std::move(e)));
    return e->get_type().id == to.id ? e : dl(DlFn::value, to, {std::move(e)});     // a ubigint as an int8
}

Expected<SExpr> ProgramQuery::compared(Fn f, SExpr a, SExpr b)
{
    const TypeId ta = a->get_type().id, tb = b->get_type().id;
    if (ta != tb) {
        // In the type of the column, so that its index serves.
        const bool da = !datalog_domain(ta).empty(), db = !datalog_domain(tb).empty();
        if (da) { LOGOS_TRY(b, typed(std::move(b), a->get_type())); }
        else if (db) { LOGOS_TRY(a, typed(std::move(a), b->get_type())); }
    }
    // A condition that is one of a column: the column is compared as it is, the constant made its type where it is a value of it.
    const auto narrow = [&](SExpr& c, const SExpr& column) {
        const TypeId t = column->get_type().id;
        if (c->get_kind() != BK::constant || c->get_type().id != TypeId::int8 || (t != TypeId::int4 && t != TypeId::int2)) return;
        const int64_t v = c->get_val().i;
        const int64_t top = t == TypeId::int4 ? INT32_MAX : INT16_MAX;
        if (v >= -top - 1 && v <= top) c = constant(Value::of_int(t, v), SqlType{t});
    };
    narrow(a, b);
    narrow(b, a);
    if (a->get_type().id != b->get_type().id) {
        const bool texts = is_string(a->get_type().id);
        const SqlType common{texts ? TypeId::text : is_float(a->get_type().id) || is_float(b->get_type().id) ? TypeId::float8 : TypeId::int8};
        LOGOS_TRY(a, ops_.coerce(std::move(a), common));
        LOGOS_TRY(b, ops_.coerce(std::move(b), common));
    }
    return call(f, SqlType{TypeId::boolean}, {by_bytes(std::move(a)), by_bytes(std::move(b))});
}

SExpr ProgramQuery::has_value(SExpr e)
{
    auto t = mk(BK::is_null, SqlType{TypeId::boolean});
    t->set_negated(true);
    t->set_args({std::move(e)});
    set_key(*t);
    return t;
}

Expected<ProgramQuery::Written> ProgramQuery::literal(const ee::Expr& e)
{
    const SqlType t = type_of(e.kind);
    if (t.id == TypeId::text) return Written{ops_.text(e.text)};
    const auto v = dl_parse(t.id, e.text);
    if (!v) return sql_error("22P02", std::format("'{}' is not a {}", e.text, to_string(e.kind)));
    return Written{constant(*v, t)};
}

Expected<ProgramQuery::Written> ProgramQuery::value(const ExprPtr& e, Body& b)
{
    switch (e->op) {
        case ExprOp::var: {
            const auto at = b.home.find(e->var);
            if (at == b.home.end()) return sql_error("XX000", std::format("variable {} of a rule is not bound", e->name));
            return at->second;
        }
        case ExprOp::unnamed: return Written{constant(Value::of_int(TypeId::int8, 0), SqlType{TypeId::int8})};
        case ExprOp::constant: return literal(*e);
        case ExprOp::aggregate: {
            LOGOS_TRY(const int at, aggregate(*e, b));
            return Written{column(b, at)};
        }
        case ExprOp::functor: {
            Written r;
            std::vector<SExpr> args;
            const auto cmp = comparisons().find(e->name);
            const auto fn = functors().find(e->name);
            if (is_range(e)) return sql_error("42601", "range(...) gives several values: it is allowed only as `X = range(...)`");
            if (cmp == comparisons().end() && fn == functors().end()) return sql_error("XX000", std::format("functor '{}' is not known", e->name));
            for (const auto& a: e->args) {
                LOGOS_TRY(auto x, value(a, b));
                r.size += x.size;
                r.partial = r.partial || x.partial;
                r.counts = r.counts || x.counts;
                if (cmp == comparisons().end() && a->kind != Kind::boolean) { LOGOS_TRY(x.e, word(std::move(x.e))); }
                args.push_back(std::move(x.e));
            }
            if (cmp != comparisons().end()) {
                LOGOS_TRY(r.e, compared(cmp->second, std::move(args[0]), std::move(args[1])));
                return r;
            }
            const DlFn f = fn->second;
            const bool divided = (f == DlFn::div || f == DlFn::mod) && divides(args[1]);
            r.partial = r.partial || !(total(f) || divided);
            if (f == DlFn::autoinc) {
                // After all that the rule has read so far: a number for each row of that.
                r.counts = true;
                if (!counter_) counter_ = ops_.work();
                args.push_back(constant(Value::of_int(TypeId::int8, *counter_), SqlType{TypeId::int8}));
                for (const SUnit& u: b.units) {
                    if (u.hi > u.lo) args.push_back(column(b, u.lo));
                }
            }
            r.e = dl(f, type_of(e->kind), std::move(args));
            return r;
        }
        case ExprOp::record: break;
    }
    return sql_error("XX000", "a rule's expression that no query has");
}

SExpr ProgramQuery::column(const Body& b, int at)
{
    for (const SUnit& u: b.units) {
        if (at >= u.lo && at < u.hi) return colref(at, u.plan->get_types()[size_t(at - u.lo)]);
    }
    return {};
}

// ---- a body

// `plan`, whose frame `corr` is over the columns of the units before it.
int ProgramQuery::beside(Body& b, RExpr plan, std::vector<SExpr> corr, const std::optional<make::Groups>& groups)
{
    const int n = int(plan->get_types().size());
    return b.add(corr.empty() ? std::move(plan) : make::lateral(std::move(plan), std::move(corr), groups), n);
}

// A body inside another: the values that it takes from there are its frame's.
std::vector<SExpr> ProgramQuery::from_outside(const std::set<int>& vars, const Body& out, Body& in)
{
    std::vector<SExpr> corr;
    for (const int v: vars) {
        const auto at = out.home.find(v);
        if (at == out.home.end()) continue;
        if (at->second.e->get_kind() == BK::constant) {
            in.home.emplace(v, at->second);
            continue;
        }
        auto o = mk(BK::outer, at->second.e->get_type());
        o->set_index(int(corr.size()));
        set_key(*o);
        corr.push_back(at->second.e);
        in.home.emplace(v, Written{o});
    }
    return corr;
}

// Over the rows of `in`. `shown`: the witnesses' variables, in the order of its columns.
Expected<SAgg> ProgramQuery::aggregation(const ee::Expr& e, Body& in, std::vector<int>& shown)
{
    SAgg agg;
    agg.fn = e.name == "count" ? AggFn::dl_count : e.name == "sum" ? AggFn::dl_sum : e.name == "min" ? AggFn::dl_min
           : e.name == "max" ? AggFn::dl_max : e.name == "pick" ? AggFn::dl_pick : AggFn::dl_mean;
    agg.type = SqlType{agg.fn == AggFn::dl_mean ? TypeId::float8 : TypeId::int8};
    if (!e.args.empty()) {
        LOGOS_TRY(auto x, value(e.args[0], in));
        LOGOS_TRY(agg.arg, word(std::move(x.e)));
        if (agg.fn != AggFn::dl_count && agg.fn != AggFn::dl_mean) agg.type = agg.arg->get_type();
    }
    else if (agg.fn == AggFn::dl_count) {
        agg.fn = AggFn::count_star;
    }
    if (agg.fn == AggFn::dl_pick) {
        LOGOS_TRY(auto x, value(e.args[1], in));
        LOGOS_TRY(agg.arg2, word(std::move(x.e)));
    }
    for (const int w: e.witnesses) {
        const auto at = in.home.find(w);
        if (at == in.home.end()) continue;
        LOGOS_TRY(auto x, word(at->second.e));
        agg.witnesses.push_back(std::move(x));
        shown.push_back(w);
    }
    return agg;
}

// The aggregate for all values of `vars` at once, those that it takes from `b`; none: its body does not give them.
Expected<std::optional<make::Groups>> ProgramQuery::groups(const ee::Expr& e, const std::set<int>& vars, const Body& b)
{
    Body in;
    in.distinct = true;
    std::vector<int> by;
    for (const int v: vars) {
        const auto at = b.home.find(v);
        if (at == b.home.end()) continue;
        if (at->second.e->get_kind() == BK::constant) in.home.emplace(v, at->second);
        else if (!gives(e.body, v)) return std::nullopt;
        else by.push_back(v);
    }
    if (by.empty()) return std::nullopt;
    LOGOS_TRY_VOID(body(e.body, in));
    make::Groups g;
    std::vector<SExpr> keys;
    for (const int v: by) {
        LOGOS_TRY(auto key, word(in.home.at(v).e));
        LOGOS_TRY(auto val, word(b.home.at(v).e));
        keys.push_back(std::move(key));
        g.vals.push_back(std::move(val));
    }
    std::vector<int> shown;
    LOGOS_TRY(auto agg, aggregation(e, in, shown));
    // Of no rows a count and a sum are 0, and another has no value.
    const SqlType t = agg.type;
    g.none.push_back(e.name != "count" && e.name != "sum" ? constant(Value::null_of(t.id), t) : constant(t.id == TypeId::float8 ? Value::of_float(t.id, 0) : Value::of_int(t.id, 0), t));
    for (const auto& w: agg.witnesses) g.none.push_back(constant(Value::null_of(w->get_type().id), w->get_type()));
    g.rows = make::aggregate(rows(std::move(in)), std::move(keys), {std::move(agg)});
    return g;
}

Expected<int> ProgramQuery::aggregate(const ee::Expr& e, Body& b)
{
    Body in;
    in.distinct = true;
    std::set<int> vars;
    needed(e, vars);
    auto corr = from_outside(vars, b, in);
    std::optional<make::Groups> all;
    within_++;
    LOGOS_TRY_VOID(body(e.body, in));
    std::vector<int> shown;
    LOGOS_TRY(auto agg, aggregation(e, in, shown));
    if (within_ <= TwiceWithin) { LOGOS_TRY(all, groups(e, vars, b)); }
    within_--;
    const bool none = agg.fn == AggFn::dl_min || agg.fn == AggFn::dl_max || agg.fn == AggFn::dl_mean || agg.fn == AggFn::dl_pick;
    const int at = beside(b, make::aggregate(rows(std::move(in)), {}, {std::move(agg)}), std::move(corr), all);
    if (none) b.values.push_back(column(b, at));          // of no rows there is none
    for (size_t i = 0; i < shown.size(); i++) b.home.try_emplace(shown[i], Written{column(b, at + 1 + int(i))});
    return at;
}

// The values of `range(..)`: a unit of one column.
Expected<SExpr> ProgramQuery::range(const ee::Expr& e, Body& b)
{
    std::vector<SExpr> corr, args;
    for (const auto& a: e.args) {
        LOGOS_TRY(auto x, value(a, b));
        LOGOS_TRY(x.e, word(std::move(x.e)));
        if (x.e->get_kind() == BK::constant) {
            args.push_back(std::move(x.e));
            continue;
        }
        auto o = mk(BK::outer, x.e->get_type());
        o->set_index(int(corr.size()));
        set_key(*o);
        args.push_back(o);
        corr.push_back(std::move(x.e));
    }
    return column(b, beside(b, make::range(std::move(args), type_of(e.kind), "range"), std::move(corr)));
}

// Computed once for a row of what the rule has read, and read where it was written.
void ProgramQuery::computed(Written& x, Body& b)
{
    auto o = mk(BK::outer, x.e->get_type());
    set_key(*o);
    x = Written{.e = column(b, beside(b, make::project(make::one(), {o}, {"?value?"}), {x.e})), .partial = x.partial};
}

// The row goes if it has no value.
void ProgramQuery::asked(Written& x, Body& b)
{
    if (!std::exchange(x.partial, false)) return;
    if (x.counts) computed(x, b);               // it is read twice
    b.values.push_back(x.e);
}

// `x = e`.
Expected<void> ProgramQuery::assign(int var, const ExprPtr& e, Body& b)
{
    if (is_range(e)) {
        LOGOS_TRY(auto x, range(*e, b));
        b.home.emplace(var, Written{std::move(x)});
        return {};
    }
    LOGOS_TRY(auto x, value(e, b));
    if (x.size > SmallValue || x.counts) computed(x, b);
    asked(x, b);
    b.home.insert_or_assign(var, std::move(x));          // not the witness of its name that an aggregate has
    return {};
}

Expected<void> ProgramQuery::body(const std::vector<Literal>& ls, Body& b)
{
    // The atoms' columns: the first place of a variable is its value, another one is equal to it.
    struct Left {
        const ExprPtr* x;
        SExpr column;
    };
    std::vector<Left> left;
    for (size_t i = 0; i < ls.size(); i++) {
        if (ls[i].kind != LitKind::atom) continue;
        const Atom& a = ls[i].atom;
        LOGOS_TRY(const auto columns, atom(a, b, b.distinct || !once(ls, i)));
        for (size_t c = 0; c < a.args.size(); c++) {
            const auto& x = a.args[c];
            if (x->op == ExprOp::unnamed) continue;
            if (x->op == ExprOp::var && b.home.emplace(x->var, Written{columns[c]}).second) continue;
            left.push_back({&x, columns[c]});
        }
    }
    // What no atom binds is bound by `x = e`, when all that e needs is bound.
    std::vector<bool> done(ls.size());
    const auto bound = [&](const ExprPtr& e) {
        std::set<int> n;
        needed(*e, n);
        return std::ranges::all_of(n, [&](int v) { return b.home.contains(v); });
    };
    for (bool more = true; more;) {
        more = false;
        for (size_t i = 0; i < ls.size(); i++) {
            if (done[i] || ls[i].kind != LitKind::constraint || ls[i].cond->name != "=") continue;
            for (const size_t side: {0u, 1u}) {
                const auto& v = ls[i].cond->args[side];
                const auto& e = ls[i].cond->args[1 - side];
                if (!bound(e)) continue;
                if (v->op == ExprOp::var && !b.home.contains(v->var)) {
                    LOGOS_TRY_VOID(assign(v->var, e, b));
                }
                else if (is_range(e) && bound(v)) {
                    LOGOS_TRY(auto x, range(*e, b));
                    LOGOS_TRY(auto is, value(v, b));
                    LOGOS_TRY(auto c, compared(Fn::eq, std::move(x), std::move(is.e)));
                    b.conds.push_back(std::move(c));
                }
                else if (v->op == ExprOp::unnamed && e->op == ExprOp::aggregate) {
                    LOGOS_TRY_VOID(aggregate(*e, b));
                }
                else {
                    continue;
                }
                done[i] = more = true;
                break;
            }
        }
    }
    for (const Left& l: left) {
        LOGOS_TRY(auto x, value(*l.x, b));
        LOGOS_TRY(auto c, compared(Fn::eq, l.column, std::move(x.e)));
        b.conds.push_back(std::move(c));
    }
    for (size_t i = 0; i < ls.size(); i++) {
        if (ls[i].kind == LitKind::negation) {
            LOGOS_TRY_VOID(absent(ls[i].atom, b));
        }
        else if (ls[i].kind == LitKind::constraint && !done[i]) {
            LOGOS_TRY(auto x, value(ls[i].cond, b));
            b.conds.push_back(std::move(x.e));
        }
    }
    return {};
}

// `!r(..)`: NOT EXISTS.
Expected<void> ProgramQuery::absent(const Atom& a, Body& b)
{
    Body in;
    LOGOS_TRY(const auto columns, atom(a, in, false));
    std::vector<SExpr> corr;
    for (size_t c = 0; c < a.args.size(); c++) {
        if (a.args[c]->op == ExprOp::unnamed) continue;
        LOGOS_TRY(auto x, value(a.args[c], b));
        asked(x, b);
        if (x.e->get_kind() != BK::constant) {
            auto o = mk(BK::outer, x.e->get_type());
            o->set_index(int(corr.size()));
            set_key(*o);
            corr.push_back(std::exchange(x.e, o));
        }
        LOGOS_TRY(auto is, compared(Fn::eq, columns[c], std::move(x.e)));
        in.conds.push_back(std::move(is));
    }
    auto e = mk(BK::exists, SqlType{TypeId::boolean});
    e->set_sub(rows(std::move(in)));
    e->set_args(std::move(corr));
    set_key(*e);
    b.conds.push_back(call(Fn::not_, SqlType{TypeId::boolean}, {std::move(e)}));
    return {};
}

// Whether it is a comparison of `e`: it is true of no NULL.
static bool compares(const SExpr& c, const SExpr& e)
{
    if (c->get_kind() != BK::call) return false;
    switch (c->get_fn()) {
        case Fn::eq: case Fn::ne: case Fn::lt: case Fn::le: case Fn::gt: case Fn::ge: break;
        default: return false;
    }
    return std::ranges::any_of(c->get_args(), [&](const SExpr& a) { return same_node(*a, *e); });
}

RExpr ProgramQuery::rows(Body b)
{
    std::vector<SExpr> asked;
    for (const SExpr& e: b.values) {
        if (std::ranges::none_of(b.conds, [&](const SExpr& c) { return compares(c, e); })) asked.push_back(has_value(e));
    }
    b.conds.append_range(std::move(asked));
    if (!b.units.empty()) return *make::block(st_, std::move(b.units), std::move(b.conds), b.width);
    return b.conds.empty() ? make::one() : make::filter(make::one(), and_all(b.conds));
}

// ---- relations

// The relation's columns in `b`, of a table those of its own types.
Expected<std::vector<SExpr>> ProgramQuery::atom(const Atom& a, Body& b, bool distinct)
{
    const int rel = a.rel_id;
    std::vector<SExpr> columns;
    const auto as_is = [&](RExpr plan) {
        const std::vector<SqlType> types = plan->get_types();
        const int lo = b.add(std::move(plan), int(types.size()));
        for (size_t i = 0; i < types.size(); i++) columns.push_back(colref(lo + int(i), types[i]));
    };
    const Input* const in = input(rel);
    if (!in) {
        if (read_as_binding(rel)) {
            LOGOS_TRY_VOID(let(rel));
            as_is(binding(rel));
            return columns;
        }
        LOGOS_TRY(auto r, relation(rel));
        as_is(std::move(r));
        return columns;
    }
    const RExpr& plan = in->rows;
    if (distinct && in->key.empty()) {
        // By their bytes, as the program compares them.
        std::vector<SExpr> xs;
        std::vector<SqlType> ts = plan->get_types();
        for (size_t i = 0; i < ts.size(); i++) {
            xs.push_back(colref(int(i), ts[i]));
            ts[i].coll = 0;
        }
        const std::vector<std::string> names = plan->get_names();
        as_is(make::distinct(make::project(plan, std::move(xs), names, ts)));
        return columns;
    }
    // A SELECT of columns alone: its FROM and its conditions are the rule's own.
    const auto join = plan->get_kind() == PK::project ? plan->get_in() : RExpr();
    if (!join || !make::is_block(join)) {
        as_is(plan);
        return columns;
    }
    const auto units = join->get_inputs();
    int width = 0;
    for (const auto& u: units) width += int(u->get_types().size());
    std::vector<int> moved(size_t(width), 0);
    for (int i = 0; i < width; i++) moved[size_t(i)] = b.width + i;
    for (const auto& e: plan->get_exprs()) columns.push_back(remap(e, moved));
    for (const auto& e: join->get_exprs()) b.conds.push_back(remap(e, moved));
    for (const auto& u: units) b.add(u, int(u->get_types().size()));
    return columns;
}

const ProgramQuery::Input* ProgramQuery::input(int rel) const
{
    const auto at = std::ranges::find(inputs_, rel, &Input::rel);
    return at == inputs_.end() || !rules_[size_t(rel)].empty() ? nullptr : &*at;
}

SqlType ProgramQuery::column_type(const Attr& a)
{
    return a.kind == Kind::unsigned_ ? SqlType{TypeId::ubigint} : SqlType{datalog_column(a)};
}

// What the rest of a body says of a variable: known, one value for each row of what was known before.
struct ProgramQuery::Known {
    std::set<int> vars;

    bool has(const ExprPtr& e) const
    {
        std::set<int> n;
        needed(*e, n);
        return std::ranges::all_of(n, [&](int v) { return vars.contains(v); });
    }
    bool take(const ExprPtr& e) { return e->op == ExprOp::var && vars.insert(e->var).second; }
};

// Whether one row at most of each atom of `ls`, but for the one at `skip`, goes with what is known.
bool ProgramQuery::follows(const std::vector<Literal>& ls, Known k, size_t skip) const
{
    std::vector<bool> met(ls.size());
    const auto determined = [&](const Atom& a) {
        const auto known = [&](size_t c) { return a.args[c]->op != ExprOp::unnamed && k.has(a.args[c]); };
        if (const Input* in = input(a.rel_id)) {
            return std::ranges::any_of(in->key, [&](const auto& key) { return std::ranges::all_of(key, known); });
        }
        for (size_t c = 0; c < a.args.size(); c++) {
            if (!known(c)) return false;
        }
        return true;
    };
    for (bool more = true; more;) {
        more = false;
        for (size_t i = 0; i < ls.size(); i++) {
            const Literal& l = ls[i];
            if (l.kind == LitKind::atom) {
                if (met[i] || (i != skip && !determined(l.atom))) continue;
                met[i] = more = true;
                for (const auto& x: l.atom.args) k.take(x);
            }
            else if (l.kind == LitKind::constraint && l.cond->name == "=") {
                for (const size_t side: {0u, 1u}) {
                    const auto& e = l.cond->args[1 - side];
                    if (!is_range(e) && k.has(e)) more = k.take(l.cond->args[side]) || more;
                }
            }
        }
    }
    for (size_t i = 0; i < ls.size(); i++) {
        if (ls[i].kind == LitKind::atom && !met[i]) return false;
        // A range's values are rows as a table's are.
        if (ls[i].kind == LitKind::constraint && ls[i].cond->name == "=") {
            for (const size_t side: {0u, 1u}) {
                const auto& e = ls[i].cond->args[1 - side];
                if (is_range(e) && !k.has(ls[i].cond->args[side])) return false;
            }
        }
    }
    return true;
}

// Whether equal rows of the table at `at` may stay: for each of its rows there is one of the whole body at most, and what the
// rule gives is made distinct.
bool ProgramQuery::once(const std::vector<Literal>& ls, size_t at) const
{
    Known k;
    for (const auto& x: ls[at].atom.args) k.take(x);
    return follows(ls, std::move(k), at);
}

// Whether the rule gives no row twice: all that its body has follows from the row.
bool ProgramQuery::unique(const Rule& r) const
{
    Known k;
    for (const auto& x: r.head.args) k.take(x);
    return follows(r.body, std::move(k), r.body.size());
}

Expected<RExpr> ProgramQuery::rule(const Rule& r, const std::vector<SqlType>& types, const std::vector<std::string>& names)
{
    Body b;
    LOGOS_TRY_VOID(body(r.body, b));
    std::vector<SExpr> head;
    for (size_t i = 0; i < types.size(); i++) {
        LOGOS_TRY(auto x, value(r.head.args[i], b));
        asked(x, b);
        LOGOS_TRY(x.e, typed(std::move(x.e), types[i]));
        head.push_back(std::move(x.e));
    }
    return make::project(rows(std::move(b)), std::move(head), names, types);
}

std::vector<SqlType> ProgramQuery::types_of(int rel) const
{
    std::vector<SqlType> r;
    for (const Attr& a: a_.program.rels[size_t(rel)].attrs) r.push_back(column_type(a));
    return r;
}

std::vector<std::string> ProgramQuery::names_of(int rel) const
{
    std::vector<std::string> r;
    for (const Attr& a: a_.program.rels[size_t(rel)].attrs) r.push_back(a.name);
    return r;
}

Expected<RExpr> ProgramQuery::rows(int output)
{
    RExpr r;
    if (by_itself(output)) {
        LOGOS_TRY_VOID(let(output));
        r = binding(output);
    }
    else { LOGOS_TRY(r, relation(output)); }
    return given(lets_.empty() ? std::move(r) : make::with(lets_, std::move(r)), a_.program.rels[size_t(output)]);
}

// A relation's rows as its rules give them.
struct ProgramQuery::Parts {
    std::vector<RExpr> of;
    bool distinct{};            // a row may be there twice

    // Not as deep as they are many.
    RExpr all(const std::vector<SqlType>& types)
    {
        for (; of.size() > 1;) {
            std::vector<RExpr> next;
            for (size_t i = 0; i + 1 < of.size(); i += 2) next.push_back(make::setop(SetOp::union_, true, of[i], of[i + 1], types));
            if (of.size() % 2) next.push_back(of.back());
            of = std::move(next);
        }
        return std::move(of[0]);
    }
};

bool ProgramQuery::recursive(int rel) const { return a_.strata[size_t(a_.stratum_of[size_t(rel)])].recursive; }

// Whether its rows depend on the order in which they come, or on how often they are computed.
bool ProgramQuery::whole(int rel) const
{
    const auto counts = [](this const auto& self, const ExprPtr& e) -> bool {
        if (!e) return false;
        const auto in = [&](const Literal& l) { return l.kind == LitKind::constraint ? self(l.cond) : std::ranges::any_of(l.atom.args, self); };
        return (e->op == ExprOp::functor && e->name == "autoinc") || std::ranges::any_of(e->args, self) || std::ranges::any_of(e->body, in);
    };
    if (!a_.program.rels[size_t(rel)].choice.empty()) return true;
    return std::ranges::any_of(rules_[size_t(rel)], [&](const Rule* r) {
        return std::ranges::any_of(r->head.args, counts) ||
               std::ranges::any_of(r->body, [&](const Literal& l) { return l.kind == LitKind::constraint ? counts(l.cond) : std::ranges::any_of(l.atom.args, counts); });
    });
}

RExpr ProgramQuery::binding(int rel) const { return make::worktable(works_.at(rel), types_of(rel), names_of(rel), {}); }

Expected<void> ProgramQuery::let(int rel)
{
    if (works_.contains(rel)) return {};
    const int within = std::exchange(within_, 0);           // it stands by itself
    if (by_itself(rel)) { LOGOS_TRY_VOID(recursion(a_.strata[size_t(a_.stratum_of[size_t(rel)])])); }
    else {
        LOGOS_TRY(auto r, relation(rel));
        works_[rel] = ops_.work();
        lets_.push_back({works_[rel], a_.program.rels[size_t(rel)].name, std::move(r), {}, {}});
    }
    within_ = within;
    return {};
}

// The relations of a recursion: the rules that read none of them, and the others.
Expected<void> ProgramQuery::recursion(const Stratum& s)
{
    std::vector<make::Let> group;
    for (const int rel: s.rels) works_[rel] = ops_.work();
    for (const int rel: s.rels) {
        std::vector<const Rule*> first, step;
        for (const Rule* r: rules_[size_t(rel)]) {
            const bool reads = std::ranges::any_of(r->body, [&](const Literal& l) { return l.kind == LitKind::atom && std::ranges::contains(s.rels, l.atom.rel_id); });
            (reads ? step : first).push_back(r);
        }
        const std::vector<SqlType> types = types_of(rel);
        LOGOS_TRY(auto init, parts(rel, first));
        make::Let l{works_[rel], a_.program.rels[size_t(rel)].name, init.all(types), {}, works_[s.rels[0]]};
        Parts steps;
        LOGOS_TRY_VOID(rules(step, rel, steps));
        l.whole = whole(rel);
        if (!steps.of.empty()) l.step = steps.all(types);
        else if (!l.whole) return sql_error("XX000", std::format("relation {} of a recursion has no rule that reads it", l.name));
        l.choice = a_.program.rels[size_t(rel)].choice;
        group.push_back(std::move(l));
    }
    lets_.append_range(std::move(group));
    return {};
}

Expected<void> ProgramQuery::rules(const std::vector<const Rule*>& rs, int rel, Parts& p)
{
    const std::vector<SqlType> types = types_of(rel);
    const std::vector<std::string> names = names_of(rel);
    std::vector<std::vector<SExpr>> facts;
    for (const Rule* r: rs) {
        const bool fact = r->body.empty() && std::ranges::all_of(r->head.args, [](const ExprPtr& x) { return x->op == ExprOp::constant; });
        if (fact) {
            auto& row = facts.emplace_back();
            for (size_t i = 0; i < types.size(); i++) {
                LOGOS_TRY(auto x, literal(*r->head.args[i]));
                LOGOS_TRY(x.e, typed(std::move(x.e), types[i]));
                row.push_back(std::move(x.e));
            }
            continue;
        }
        LOGOS_TRY(auto x, rule(*r, types, names));
        p.distinct = p.distinct || !unique(*r);
        p.of.push_back(std::move(x));
    }
    p.distinct = p.distinct || facts.size() > 1;
    if (!facts.empty()) p.of.push_back(make::values(facts, types, names));
    return {};
}

Expected<ProgramQuery::Parts> ProgramQuery::parts(int rel, const std::vector<const Rule*>& rs)
{
    if (stack_too_deep()) [[unlikely]] return stack_depth_error();
    const std::vector<SqlType> types = types_of(rel);
    const std::vector<std::string> names = names_of(rel);
    Parts p;
    if (const auto at = std::ranges::find(inputs_, rel, &Input::rel); at != inputs_.end()) {
        // A table that has rows of rules too.
        const RExpr& plan = at->rows;
        std::vector<SExpr> xs;
        for (size_t i = 0; i < types.size(); i++) {
            LOGOS_TRY(auto x, typed(colref(int(i), plan->get_types()[i]), types[i]));
            xs.push_back(std::move(x));
        }
        p.of.push_back(make::project(plan, std::move(xs), names, types));
    }
    LOGOS_TRY_VOID(rules(rs, rel, p));
    if (p.of.empty()) p.of.push_back(make::values({}, types, names));
    p.distinct = p.distinct || p.of.size() > 1;
    return p;
}

Expected<RExpr> ProgramQuery::relation(int rel)
{
    LOGOS_TRY(auto p, parts(rel, rules_[size_t(rel)]));
    auto r = p.all(types_of(rel));
    return p.distinct ? make::distinct(std::move(r)) : std::move(r);
}

// The program's rows as its columns show them: a numeric without zeros behind it, no -0, an unsigned number as a bigint.
Expected<RExpr> ProgramQuery::given(RExpr r, const RelDecl& d)
{
    std::vector<SExpr> xs;
    bool same = true;
    for (size_t i = 0; i < d.attrs.size(); i++) {
        const SqlType t = column_type(d.attrs[i]), to{datalog_column(d.attrs[i])};
        auto x = colref(int(i), t);
        if (t.id == TypeId::numeric) x = call(Fn::trim_scale, to, {std::move(x)});
        else if (is_float(t.id)) x = dl(DlFn::word, to, {std::move(x)});
        else if (t.id != to.id) x = dl(DlFn::value, to, {std::move(x)});
        else { xs.push_back(std::move(x)); continue; }
        same = false;
        xs.push_back(std::move(x));
    }
    if (same) return r;
    const std::vector<std::string> names = r->get_names();
    return make::project(std::move(r), std::move(xs), names);
}

}   // namespace memoria::sql
