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

// SQL's types in a Datalog program (docs/sql-datalog-views-design.md, 15): dates, times and booleans as numbers, numeric and uuid
// as symbols. The engines see the kinds only. What a program may do with such values is looked at here, and its constants are made
// the words that the values have.

#include <memoria/sql/datalog.hpp>
#include <memoria/sql/dense_row.hpp>
#include <memoria/sql/errors.hpp>
#include <memoria/sql/numeric.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <format>
#include <map>
#include <mutex>
#include <regex>
#include <set>

namespace memoria::sql {

using namespace memoria::ee;

namespace {

struct Domain {
    char letter;
    std::string_view name;
    TypeId type;
    Kind kind;
    std::string_view like;     // a constant of it, as an example
    std::string_view minus{};  // what a difference is a number of; empty: there is none
    bool plus{};               // such a number may be added
};
constexpr std::array DOMAINS{
    Domain{'b', "boolean", TypeId::boolean, Kind::number, "true"},
    Domain{'d', "date", TypeId::date, Kind::number, "2026-12-31", "days", true},
    Domain{'t', "time", TypeId::time, Kind::number, "23:59:59", "microseconds"},
    Domain{'p', "timestamp", TypeId::timestamp, Kind::number, "2026-12-31 23:59:59", "microseconds", true},
    Domain{'z', "timestamptz", TypeId::timestamptz, Kind::number, "2026-12-31 23:59:59+00", "microseconds", true},
    Domain{'m', "numeric", TypeId::numeric, Kind::symbol, "12.50"},
    Domain{'u', "uuid", TypeId::uuid, Kind::symbol, "a0eebc99-9c0b-4ef8-bb6d-6bb9bd380a11"},
};

// Those of a value that a program can only pass on and compare by `=`: `.decl` does not know them, and whoever has the program names
// them "=type" (docs/reeve-actors-design.md, 4). One of each name, for good.
const Domain* opaque_domain(std::string_view name)
{
    static std::mutex m;
    static std::map<std::string, Domain, std::less<>> all;
    const std::lock_guard lock(m);
    auto at = all.find(name);
    if (at == all.end()) {
        at = all.emplace(std::string(name), Domain{}).first;
        at->second = {'=', std::string_view(at->first).substr(1), TypeId::unknown, Kind::symbol, ""};
    }
    return &at->second;
}

const Domain* domain_of(std::string_view name)
{
    if (name.starts_with('=')) return opaque_domain(name);
    const auto at = std::ranges::find(DOMAINS, name, &Domain::name);
    return at == DOMAINS.end() ? nullptr : &*at;
}
const Domain* domain_of(TypeId t) noexcept
{
    const auto at = std::ranges::find(DOMAINS, t, &Domain::type);
    return at == DOMAINS.end() ? nullptr : &*at;
}

// What says the same whatever the session's DateStyle and TimeZone are, and at any time: not 1/2/2026, not now.
bool is_steady(TypeId t, const std::string& text)
{
    static const std::regex date(R"(\s*(-?infinity|epoch|\d{4,}-\d{1,2}-\d{1,2}( BC)?)\s*)");
    static const std::regex time(R"(\s*\d{1,2}:\d{2}(:\d{2}(\.\d+)?)?\s*)");
    static const std::regex stamp(R"(\s*(-?infinity|epoch|\d{4,}-\d{1,2}-\d{1,2}([ T]\d{1,2}:\d{2}(:\d{2}(\.\d+)?)?)?( BC)?)\s*)");
    static const std::regex zoned(R"(\s*(-?infinity|epoch|\d{4,}-\d{1,2}-\d{1,2}[ T]\d{1,2}:\d{2}(:\d{2}(\.\d+)?)?\s*(Z|UTC|[+-]\d{1,2}(:?\d{2})?)( BC)?)\s*)");
    switch (t) {
        case TypeId::date: return std::regex_match(text, date);
        case TypeId::time: return std::regex_match(text, time);
        case TypeId::timestamp: return std::regex_match(text, stamp);
        case TypeId::timestamptz: return std::regex_match(text, zoned);
        default: return true;
    }
}

class Types {
public:
    explicit Types(Program& p, bool texts): p_(p), texts_(texts) {}

    std::optional<DatalogError> run(Rule& r)
    {
        vars_.clear();
        // What the atoms say of the variables, then what is equal to a value whose type is known, until there is no more.
        do {
            more_ = false;
            atoms(r, [&](const ExprPtr& x, const Domain* d) {
                if (x->op == ExprOp::var) learn(*x, d);
            });
            each(r.body, [&](const Expr& e) {
                if (e.op == ExprOp::functor && e.name == "=" && e.args.size() == 2) {
                    for (const size_t i: {0u, 1u}) {
                        if (const auto t = of(*e.args[i]); t && e.args[1 - i]->op == ExprOp::var) learn(*e.args[1 - i], *t);
                    }
                }
            });
        } while (more_ && !error_);
        atoms(r, [&](const ExprPtr& x, const Domain* d) { is(*x, d); });
        body(r.body);
        return std::exchange(error_, std::nullopt);
    }

    // `x` as a value of this type, or none: of a plain one.
    void is(Expr& x, const Domain* d)
    {
        if (error_ || x.op == ExprOp::unnamed) return;
        if (x.op == ExprOp::constant) {
            constant(x, d);
            return;
        }
        inside(x);
        const auto t = of(x);
        if (error_ || !t || *t == d) return;
        fail(x.loc, std::format("{} is a {}, not a {}", x.op == ExprOp::var ? "variable " + x.name : std::format("'{}'", x.name), called(*t), called(d)),
             "42804",
             *t && d ? "" : "A value of an SQL type is of that type only: compute it as another in an SQL view, and name the view in .table.");
    }
    std::optional<DatalogError> error() { return std::exchange(error_, std::nullopt); }

private:
    Program& p_;
    const bool texts_;
    std::map<std::string, const Domain*, std::less<>> vars_;
    std::set<const Expr*> done_;                 // constants that are words already: rules may share them
    std::optional<DatalogError> error_;
    bool more_{};

    static std::string_view called(const Domain* d) noexcept { return d ? d->name : "number, float or symbol"; }

    void fail(Loc at, std::string what, std::string code, std::string hint)
    {
        if (!error_) error_ = DatalogError{at, std::move(what), std::move(code), std::move(hint)};
    }

    void learn(const Expr& var, const Domain* d)
    {
        const auto [at, fresh] = vars_.try_emplace(var.name, d);
        more_ = more_ || fresh;
        if (at->second != d) {
            fail(var.loc, std::format("variable {} is a {} here and a {} elsewhere", var.name, called(d), called(at->second)), "42804", "");
        }
    }

    template <typename F>
    void atom(const Atom& a, F& f)
    {
        const int id = p_.find_rel(a.rel);
        if (id < 0 || p_.rels[size_t(id)].attrs.size() != a.args.size()) return;    // analyse() says it
        for (size_t i = 0; i < a.args.size(); i++) f(a.args[i], domain_of(p_.rels[size_t(id)].attrs[i].domain));
    }
    template <typename F>
    void atoms(Rule& r, F&& f)
    {
        atom(r.head, f);
        atoms_in(r.body, f);
    }
    template <typename F>
    void atoms_in(const std::vector<Literal>& ls, F& f)
    {
        for (const Literal& l: ls) {
            if (l.kind != LitKind::constraint) atom(l.atom, f);
        }
        each(ls, [&](const Expr& e) {
            for (const Literal& l: e.body) {
                if (l.kind != LitKind::constraint) atom(l.atom, f);
            }
        });
    }
    // Every expression, those of the aggregates' bodies too.
    template <typename F>
    void each(const std::vector<Literal>& ls, const F& f)
    {
        const auto down = [&](const auto& self, const Expr& e) -> void {
            f(e);
            for (const auto& a: e.args) {
                if (a) self(self, *a);
            }
            for (const Literal& l: e.body) {
                if (l.cond) self(self, *l.cond);
                for (const auto& a: l.atom.args) self(self, *a);
            }
        };
        for (const Literal& l: ls) {
            if (l.cond) down(down, *l.cond);
            for (const auto& a: l.atom.args) down(down, *a);
        }
    }

    // The type of its value, by what its parts are; none: they do not say yet.
    std::optional<const Domain*> of(const Expr& e) const
    {
        const Domain* const plain = nullptr;
        switch (e.op) {
            case ExprOp::var: {
                const auto at = vars_.find(e.name);
                return at == vars_.end() ? std::nullopt : std::optional(at->second);
            }
            case ExprOp::constant:
                return e.literal_string || done_.contains(&e) ? std::nullopt : std::optional(plain);
            case ExprOp::aggregate:
                return (e.name == "min" || e.name == "max") && !e.args.empty() ? of(*e.args[0]) : std::optional(plain);
            case ExprOp::functor: break;
            default: return std::nullopt;
        }
        if (e.name == "@rf") return domain_of(e.domain);
        if (e.name == "min" || e.name == "max") return of_any(e);
        if ((e.name == "+" || e.name == "-") && e.args.size() == 2) {
            const auto a = of(*e.args[0]), b = of(*e.args[1]);
            if (!a || !b) return std::nullopt;
            if (*a && *b) return plain;
            return *a ? a : b;
        }
        return plain;
    }
    std::optional<const Domain*> of_any(const Expr& e) const
    {
        std::optional<const Domain*> r;
        for (const auto& a: e.args) {
            if (const auto t = of(*a); t && (!r || *t)) r = t;
        }
        return r;
    }

    void body(const std::vector<Literal>& ls)
    {
        for (const Literal& l: ls) {
            if (l.cond) inside(*l.cond);
        }
    }

    // What an expression does with its parts.
    void inside(Expr& e)
    {
        if (error_) return;
        if (e.op == ExprOp::aggregate) {
            auto f = [&](const ExprPtr& x, const Domain* d) { is(*x, d); };
            atoms_in(e.body, f);
            body(e.body);
            if (e.args.empty()) return;
            const auto t = of(*e.args[0]);
            if (t && *t && ((e.name != "min" && e.name != "max") || (*t)->kind == Kind::symbol)) return cannot(e, **t);
            is(*e.args[0], t.value_or(nullptr));
            for (size_t i = 1; i < e.args.size(); i++) is(*e.args[i], of(*e.args[i]).value_or(nullptr));   // what a pick is drawn by
            return;
        }
        if (e.op != ExprOp::functor || e.name == "@text") return;
        if (e.name == "@pack" && Program::is_fact_type(e.text)) {
            // A fact has the types of its relation's columns, after its name.
            const std::string_view name = std::string_view(e.text).substr(Program::FACT.size() + 1);
            const int id = p_.find_rel(name.starts_with('!') ? name.substr(1) : name);
            if (id < 0 || p_.rels[size_t(id)].attrs.size() + 1 != e.args.size()) return;    // analyse() says it
            for (size_t i = 1; i < e.args.size(); i++) is(*e.args[i], domain_of(p_.rels[size_t(id)].attrs[i - 1].domain));
            return;
        }
        if (texts_ && e.name == "to_string" && e.args.size() == 1) {
            const Domain* d = of(*e.args[0]).value_or(nullptr);
            if (d && d->kind == Kind::symbol && d->letter != '=') {
                is(*e.args[0], d);
                auto type = std::make_shared<Expr>();
                type->op = ExprOp::constant;
                type->loc = e.loc;
                type->text = d->name;
                type->literal_string = true;
                e.name = "@text";
                e.args.push_back(std::move(type));
                return;
            }
        }
        const bool sum = (e.name == "+" || e.name == "-") && e.args.size() == 2;
        if (sum) {
            const auto a = of(*e.args[0]), b = of(*e.args[1]);
            const Domain *x = a.value_or(nullptr), *y = b.value_or(nullptr);
            if (!x && !y) return each_is(e, nullptr);
            if (x && y ? e.name == "+" || x != y || x->minus.empty() : !(x ? x : y)->plus || (e.name == "-" && !x)) return cannot(e, x ? *x : *y);
            is(*e.args[0], x);
            is(*e.args[1], y);
            return;
        }
        const bool equal = e.name == "=" || e.name == "!=";
        const bool order = e.name == "<" || e.name == "<=" || e.name == ">" || e.name == ">=" || e.name == "min" || e.name == "max";
        const auto t = of_any(e);
        const Domain* d = t.value_or(nullptr);
        if (d && !equal && (!order || d->kind == Kind::symbol)) return cannot(e, *d);
        each_is(e, d);
    }
    void each_is(Expr& e, const Domain* d)
    {
        for (const auto& a: e.args) is(*a, d);
    }

    void cannot(const Expr& e, const Domain& d)
    {
        const std::string what = e.name == "@pack" ? "a record cannot have a field that" : std::format("'{}' takes no value that", e.name);
        const std::string can = d.kind == Kind::symbol ? "only compares such values by = and !="
                              : d.plus                 ? std::format("compares such values, subtracts one from another, which gives {}, and adds {} to one", d.minus, d.minus)
                              : !d.minus.empty()       ? std::format("compares such values and subtracts one from another, which gives {}", d.minus)
                                                       : "compares such values";
        fail(e.loc, std::format("{} is a {}", what, d.name), "42804", std::format("A program {}. Compute anything else in an SQL view, and name the view in .table.", can));
    }

    void constant(Expr& e, const Domain* d)
    {
        if (!d || done_.contains(&e)) return;
        if (d->letter == '=') return fail(e.loc, std::format("a constant is no {}", d->name), "42804", "A program passes such values on and compares them with one another by = and !=.");
        const std::string how = std::format("Write it as \"{}\".", d->like);
        if (!e.literal_string) return fail(e.loc, std::format("{} is a number, not a {}", e.text, d->name), "42804", how);
        if (!is_steady(d->type, e.text)) {
            return fail(e.loc, std::format("\"{}\" is not a {} that says the same in every session and at any time", e.text, d->name), "22007", how);
        }
        TextPool pool;
        auto v = parse_value(e.text, SqlType{d->type}, pool);
        if (v) v = to_datalog(d->type, *v, pool);
        if (!v) return fail(e.loc, sql_message(v.error()), sqlstate(v.error()), how);
        if (d->kind == Kind::symbol) {
            e.text = std::string(v->s);
        }
        else {
            e.text = std::to_string(v->i);
            e.literal_string = false;
        }
        done_.insert(&e);
    }
};

}

std::optional<Kind> datalog_kind(TypeId t) noexcept
{
    switch (t) {
        case TypeId::int2:
        case TypeId::int4:
        case TypeId::int8: return Kind::number;
        case TypeId::float4:
        case TypeId::float8: return Kind::float_;
        case TypeId::text:
        case TypeId::varchar: return Kind::symbol;
        default: break;
    }
    const Domain* d = domain_of(t);
    return d ? std::optional(d->kind) : std::nullopt;
}

TypeId datalog_column(const Attr& a) noexcept
{
    if (const Domain* d = domain_of(a.domain)) return d->type;
    return a.kind == Kind::symbol ? TypeId::text : a.kind == Kind::float_ ? TypeId::float8 : TypeId::int8;
}

char datalog_letter(TypeId t) noexcept
{
    const Domain* d = domain_of(t);
    return d ? d->letter : t == TypeId::int8 ? 'n' : t == TypeId::float8 ? 'f' : 's';
}

TypeId datalog_type(char letter) noexcept
{
    const auto at = std::ranges::find(DOMAINS, letter, &Domain::letter);
    return at != DOMAINS.end() ? at->type : letter == 'n' ? TypeId::int8 : letter == 'f' ? TypeId::float8 : TypeId::text;
}

std::string_view datalog_domain(TypeId t) noexcept
{
    const Domain* d = domain_of(t);
    return d ? d->name : std::string_view();
}

std::optional<Kind> datalog_domain_kind(std::string_view name) noexcept
{
    const Domain* d = domain_of(name);
    return d ? std::optional(d->kind) : std::nullopt;
}

Expected<Value> to_datalog(TypeId t, const Value& v, TextPool& pool)
{
    switch (t) {
        case TypeId::boolean: return Value::of_int(TypeId::int8, v.b);
        case TypeId::date: case TypeId::time: case TypeId::timestamp: case TypeId::timestamptz: return Value::of_int(TypeId::int8, v.i);
        case TypeId::uuid: return Value::of_text(TypeId::text, v.s);
        case TypeId::numeric: {
            LOGOS_TRY(const auto n, trim_scale(v.n, pool));
            const Value plain = Value::of_numeric(n);
            const SqlType type{TypeId::numeric};
            std::vector<uint8_t> bytes;
            dense::encode(std::span(&type, 1), std::span(&plain, 1), bytes);
            return Value::of_text(TypeId::text, pool.keep(std::string(bytes.begin(), bytes.end())));
        }
        default: return v;
    }
}

Expected<Value> from_datalog(TypeId t, const Value& v)
{
    switch (t) {
        case TypeId::boolean: return Value::of_bool(v.i != 0);
        case TypeId::date: case TypeId::time: case TypeId::timestamp: case TypeId::timestamptz: return Value::of_int(t, v.i);
        case TypeId::uuid: return Value::of_text(t, v.s);
        case TypeId::numeric: {
            const SqlType type{t};
            Value n;
            LOGOS_TRY_VOID(dense::decode(std::span(&type, 1), {reinterpret_cast<const uint8_t*>(v.s.data()), v.s.size()}, std::span(&n, 1)));
            return n;
        }
        default: return v;
    }
}

std::optional<std::string> datalog_text(std::string_view domain, std::string_view value)
{
    const Domain* d = domain_of(domain);
    if (!d) return std::nullopt;
    const auto v = from_datalog(d->type, Value::of_text(TypeId::text, value));
    if (!v) return std::nullopt;
    const auto t = format(*v);
    return t ? std::optional(std::string(*t)) : std::nullopt;
}

std::optional<DatalogError> set_table_types(DatalogView& view, std::span<const std::vector<TypeId>> tables, bool texts)
{
    Program& p = view.program;
    Types types(p, texts);
    for (size_t t = 0; t < view.tables.size() && t < tables.size(); t++) {
        RelDecl& r = p.rels.change(size_t(p.find_rel(view.tables[t].rel)));
        for (size_t i = 0; i < r.attrs.size() && i < tables[t].size(); i++) {
            const TypeId type = tables[t][i];
            Attr& a = r.attrs[i];
            a.kind = datalog_kind(type).value_or(Kind::number);
            a.domain = std::string(datalog_domain(type));
            a.type_name = a.domain.empty() ? std::string(to_string(a.kind)) : a.domain;
            if (const auto& c = view.tables[t].columns[i]; c.value) types.is(*c.value, domain_of(type));
            if (auto e = types.error()) return e;
        }
    }
    if (std::ranges::none_of(p.rels, [](const RelDecl& r) { return std::ranges::any_of(r.attrs, [](const Attr& a) { return !a.domain.empty(); }); })) {
        return std::nullopt;
    }
    for (Rule& r: p.rules) {
        if (auto e = types.run(r)) return e;
    }
    return std::nullopt;
}

}
