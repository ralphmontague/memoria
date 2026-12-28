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

#include "actor_kind.hpp"

#include "vm.hpp"

#include <memoria/sql/datalog.hpp>
#include <memoria/sql/dense_row.hpp>
#include <memoria/sql/errors.hpp>
#include <memoria/sql/numeric.hpp>

#include <algorithm>
#include <format>
#include <functional>
#include <set>

namespace memoria::sql::reeve {

using flow::Word;

Unexpected told(std::string_view text, const std::vector<Diag>& errors);

namespace {

constexpr std::string_view Failed = ".failed", Unknown = ".unknown", CancelName = "reeve_cancel_";

// A constant of the module as Datalog writes one; none: it has no such value.
std::optional<std::string> literal(const Val& v)
{
    auto quoted = [](std::string_view s) {
        std::string r = "\"";
        for (char c: s) {
            if (c == '"' || c == '\\') r += '\\';
            if (c == '\n') r += "\\n";
            else if (c == '\t') r += "\\t";
            else if (c == '\r') r += "\\r";
            else r += c;
        }
        return r + "\"";
    };
    auto number = [](std::string s) { return s.starts_with('-') ? "(" + s + ")" : s; };
    switch (v.type()) {
        case VT::boolean: return v.b() ? "\"true\"" : "\"false\"";
        case VT::integer: return number(std::to_string(v.i()));
        case VT::real: {
            std::string s = std::format("{}", v.d());
            if (s.find_first_of(".e") == std::string::npos) s += ".0";
            if (s.find("nan") != std::string::npos || s.find("inf") != std::string::npos) return std::nullopt;
            return number(std::move(s));
        }
        case VT::text: return quoted(v.text());
        case VT::scalar: {
            const auto& s = v.as<ScalarO>();
            if (s.type.id == TypeId::interval) {
                if (s.v.iv.months) return std::nullopt;
                return number(std::to_string(s.v.iv.us + int64_t(s.v.iv.days) * 86400 * USECS_PER_SEC));
            }
            if (!datalog_kind(s.type.id)) return std::nullopt;
            const auto t = format(s.v);
            return t ? std::optional(quoted(*t)) : std::nullopt;
        }
        default: return std::nullopt;
    }
}

std::string quoted_name(std::string_view n)
{
    std::string r = "\"";
    for (char c: n) r += c == '"' ? std::string("\"\"") : std::string(1, c);
    return r + "\"";
}

class Maker {
public:
    Maker(Run& run, std::shared_ptr<const Program> p, int actor): run_(run), p_(*p), a_(p->module->actors[size_t(actor)]), k_(std::make_shared<ActorKind>())
    {
        k_->program = std::move(p);
        k_->number = actor;
    }

    Expected<std::shared_ptr<const ActorKind>> make()
    {
        LOGOS_TRY_VOID(columns());
        if (!errors_.empty()) return told(p_.text, errors_);
        LOGOS_TRY_VOID(handlers());
        LOGOS_TRY_VOID(rules());
        if (!errors_.empty()) return told(p_.text, errors_);
        tables();
        LOGOS_TRY_VOID(modules(k_->program));
        return std::shared_ptr<const ActorKind>(k_);
    }

private:
    Run& run_;
    const Program& p_;
    const Actor& a_;
    std::shared_ptr<ActorKind> k_;
    std::vector<Diag> errors_;
    ee::Program decl_;                // the machine's relations

    void error(Pos at, std::string what, std::string hint = {}) { errors_.push_back({at, std::move(what), std::move(hint)}); }

    Expected<ActorKind::Column> column(const std::string& name, const Type& t)
    {
        ActorKind::Column c;
        c.name = name;
        c.null = t.opt || !t.given() || t.name == "any";
        if (t.name == "actor") c.type = SqlType{TypeId::uuid};
        else { LOGOS_TRY(c.type, run_.type_of_column(p_, t)); }
        const auto k = datalog_kind(c.type.id);
        if (k && !c.null) {
            c.kind = *k;
            c.domain = std::string(datalog_domain(c.type.id));
        }
        else {
            c.kind = ee::Kind::symbol;
            c.domain = "=" + (t.given() ? type_text(t) : std::string("any"));
        }
        return c;
    }
    static ee::Attr attr(const ActorKind::Column& c)
    {
        ee::Attr a;
        a.name = c.name;
        a.kind = c.kind;
        a.domain = c.domain;
        a.type_name = !c.domain.empty() ? c.domain.substr(c.opaque()) : c.kind == ee::Kind::symbol ? "symbol" : c.kind == ee::Kind::float_ ? "float" : "number";
        return a;
    }
    void declare(const std::string& name, ee::RelKind is, const std::vector<ActorKind::Column>& cols)
    {
        ee::RelDecl d;
        d.name = name;
        d.is = is;
        for (const auto& c: cols) d.attrs.push_back(attr(c));
        decl_.rels.push_back(std::move(d));
    }

    Expected<void> columns()
    {
        for (const auto& r: a_.rels) {
            if (r.name == "now" || r.name.starts_with("sys_") || r.name.starts_with("reeve_")) {
                error(r.pos, std::format("`{}` is a name of the language's own", r.name), r.name == "now" ? "`now()` is the step's time, `now(t)` in a rule" : "");
            }
            if (r.kind != Rel::event && r.cols.empty()) error(r.pos, std::format("`{}` has no columns, and its one row would say only that it is there", r.name), std::format("give it one: `{} {}(on: bool);`", r.kind == Rel::state ? "state" : "timer", r.name));
            ActorKind::Relation x;
            x.is = r.kind;
            x.rel = &r;
            for (const auto& c: r.cols) {
                LOGOS_TRY(auto col, column(c.name, c.type));
                if (c.name == "reeve_actor") error(c.pos, "`reeve_actor` is a name of the language's own");
                x.columns.push_back(std::move(col));
            }
            if (r.kind == Rel::timer && !x.columns.empty() && x.columns[0].null) error(r.pos, "a timer's time is not null");
            declare(r.name, r.kind == Rel::event ? ee::RelKind::event : r.kind == Rel::state ? ee::RelKind::state : ee::RelKind::timer, x.columns);
            k_->relations.push_back(std::move(x));
        }
        for (int i: a_.fns) {
            const Fn& f = *p_.module->fns[size_t(i)];
            if (f.kind != FnKind::action) continue;
            ActorKind::Action x;
            x.fn = i;
            x.def = &f;
            for (const auto& c: f.params) {
                LOGOS_TRY(auto col, column(c.name, c.type));
                x.columns.push_back(std::move(col));
            }
            declare(f.name, ee::RelKind::action, x.columns);
            auto more = x.columns;
            if (f.once) declare(f.name + std::string(Unknown), ee::RelKind::event, more);
            more.push_back({"why", SqlType{TypeId::text}, false, ee::Kind::symbol, {}});
            declare(f.name + std::string(Failed), ee::RelKind::event, more);
            if (!f.within.empty()) {
                TextPool pool;
                auto v = parse_value(f.within, SqlType{TypeId::interval}, pool);
                const int64_t us = !v || v->iv.months ? 0 : v->iv.us + int64_t(v->iv.days) * 86400 * USECS_PER_SEC;
                if (us <= 0) error(f.pos, std::format("`within \"{}\"` is no time that passes", f.within), "write `within \"5 minutes\"`; a month is of no certain length");
                x.within = us;
            }
            k_->actions.push_back(std::move(x));
        }
        declare("reeve_memo", ee::RelKind::state, {{"key", SqlType{TypeId::int8}, false, ee::Kind::number, {}}, {"value", SqlType{TypeId::int8}, false, ee::Kind::number, {}}});
        declare("reeve_ledger", ee::RelKind::state, {{"id", SqlType{TypeId::int8}, false, ee::Kind::number, {}}, {"body", SqlType{TypeId::text}, false, ee::Kind::symbol, {}}});
        return {};
    }

    Expected<void> handlers()
    {
        const auto& codes = p_.handler_codes[size_t(k_->number)];
        for (size_t i = 0; i < a_.handlers.size(); i++) {
            const Fn& h = *a_.handlers[i];
            if (!h.outcome.empty()) {
                for (auto& x: k_->actions) {
                    if (x.def->name == h.event) (h.outcome == "failed" ? x.on_failed : x.on_unknown) = codes[i];
                }
            }
            else if (const int r = k_->relation(h.event); r >= 0) k_->relations[size_t(r)].handler = codes[i];
            else if (h.event == "new") k_->on_new = codes[i];
            else if (h.event == "upgrade") {
                k_->on_upgrade = codes[i];
                k_->upgrade = &h;
            }
        }
        return {};
    }

    // The sets of rules as one text, their constants in it.
    Expected<std::optional<RulesRead>> read()
    {
        RulesText all;
        for (size_t i = 0; i < a_.rules.size(); i++) {
            const Rules& r = a_.rules[i];
            LOGOS_TRY(const auto cs, run_.call(k_->program, p_.actor_rules_codes[size_t(k_->number)][i], {}));
            std::vector<std::string> literals;
            const auto& vs = cs.as<ArrayO>().v;
            for (size_t c = 0; c < vs.size(); c++) {
                auto t = literal(vs[c]);
                if (!t) {
                    const bool months = vs[c].is(VT::scalar) && vs[c].as<ScalarO>().type.id == TypeId::interval;
                    error(r.text.captures[c].at, months ? std::string("rules count in microseconds, and a month is of no certain length") : std::format("{} is no value of a rule", kind_of(vs[c])), months ? "write it in days" : "");
                }
                literals.push_back(std::move(t).value_or("0"));
            }
            auto t = rules_text(r, &literals);
            for (auto x: t.runs) {
                x.at += uint32_t(all.text.size());
                all.runs.push_back(x);
            }
            all.text += t.text + "\n";
        }
        if (all.runs.empty()) return std::optional<RulesRead>{};
        auto read = read_rules(std::move(all), a_.rules[0].pos);
        if (!read) {
            error(read.error().at, read.error().what, read.error().hint);
            return std::optional<RulesRead>{};
        }
        return std::optional(std::move(*read));
    }

    Expected<void> rules()
    {
        LOGOS_TRY(auto read, this->read());
        if (!errors_.empty()) return {};
        auto place = [&](ee::Loc l) { return read && l.line ? read->text.place(datalog_offset(read->text.text, l)) : a_.pos; };
        DatalogView types;            // the program as whoever knows SQL's types looks at it
        if (read) {
            auto rules = std::move(read->program.rules);
            read->program.rules.clear();
            for (auto& r: rules) heads(r, place);
            if (!errors_.empty()) return {};
            read->program.rules = std::move(rules);
            for (const auto& d: read->program.rels) {
                if (decl_.find_rel(d.name) >= 0) error(place(d.loc), std::format("`{}` is declared by the actor", d.name));
            }
            std::vector<ee::RelDecl> known(decl_.rels.begin(), decl_.rels.end());
            ee::RelDecl now;
            now.name = "now";
            now.attrs.push_back({"time", ee::Kind::number, "timestamptz", {}, "timestamptz"});
            known.push_back(now);
            auto derived = derived_relations(*read, known);
            if (!derived) {
                error(derived.error().at, "rules: " + derived.error().what, derived.error().hint);
                return {};
            }
            types.program = std::move(read->program);
            for (const auto& d: known) types.program.rels.push_back(d);
            for (const auto& d: *derived) types.program.rels.push_back(d);
            if (auto e = set_table_types(types, {}, true)) error(place(e->loc), "rules: " + e->what, e->hint);
            if (!errors_.empty()) return {};
        }
        circuit::set_value_text(datalog_text);
        ee::Program whole = std::move(types.program);
        const auto rules = std::exchange(whole.rules, {});
        std::vector<ee::RelDecl> rels;
        if (read) {
            for (const auto& d: whole.rels) if (d.name != "now") rels.push_back(d);
        }
        else rels.assign(decl_.rels.begin(), decl_.rels.end());
        whole.rels = {};
        for (auto& d: rels) whole.rels.push_back(std::move(d));
        whole.file = "rules";
        auto machine = std::make_unique<circuit::Machine>();
        auto wrong = [&](const Error& e) {
            const DatalogError x = datalog_error(e);
            error(place(x.loc), "rules: " + x.what, x.hint);
        };
        if (auto r = machine->declare(whole); !r) {
            wrong(r.error());
            return {};
        }
        for (const auto& r: rules) {
            auto added = machine->add(r, "rules");
            if (!added) wrong(added.error());
        }
        if (!errors_.empty()) return {};
        places(*machine);
        auto type = circuit::MachineType::make(std::move(machine));
        if (!type) return Unexpected(std::move(type.error()));
        k_->type = std::move(*type);
        return {};
    }

    // What a rule's head does to what the actor has.
    void heads(ee::Rule& r, const std::function<Pos(ee::Loc)>& place)
    {
        ee::Atom& h = r.head;
        if (const int i = k_->relation(h.rel); i >= 0) {
            k_->relations[size_t(i)].by_rules = true;
            return;
        }
        const int i = k_->action(h.rel);
        if (i < 0 && (h.rel == "reply" || h.rel == "reject")) {
            error(place(h.loc), std::format("rules: `{}` belongs to a handler", h.rel), "`on event(..) { .. }` gives the answer, and may refuse the message");
        }
        if (i < 0) return;
        auto& x = k_->actions[size_t(i)];
        if (h.change == '+') {
            error(place(h.loc), std::format("rules: `{}` is an action: it is ordered by `{}(..) :- ..`", h.rel, h.rel));
            return;
        }
        if (h.change != '-') return;
        if (h.args.size() != x.columns.size()) {
            error(place(h.loc), std::format("rules: `{}` has {} columns, {} given", h.rel, x.columns.size(), h.args.size()));
            return;
        }
        ActorKind::Cancel c;
        std::vector<ee::ExprPtr> args;
        std::vector<ActorKind::Column> cols;
        std::string mask;
        for (size_t k = 0; k < h.args.size(); k++) {
            const bool given = h.args[k]->op != ee::ExprOp::unnamed;
            c.given.push_back(given);
            mask += given ? '1' : '0';
            if (!given) continue;
            args.push_back(h.args[k]);
            cols.push_back(x.columns[k]);
        }
        const std::string name = std::string(CancelName) + h.rel + "_" + mask;
        if (decl_.find_rel(name) < 0) {
            declare(name, ee::RelKind::action, cols);
            x.cancels.push_back(std::move(c));
        }
        h.rel = name;
        h.change = 0;
        h.args = std::move(args);
    }

    void places(const circuit::Machine& m)
    {
        const auto& d = m.declared();
        auto at = [&](const std::string& n) { return size_t(d.find_rel(n)); };
        for (auto& r: k_->relations) r.at = at(r.name());
        for (auto& x: k_->actions) {
            x.at = at(x.def->name);
            x.failed = at(x.def->name + std::string(Failed));
            if (x.def->once) x.unknown = at(x.def->name + std::string(Unknown));
            for (auto& c: x.cancels) {
                std::string mask;
                for (const bool g: c.given) mask += g ? '1' : '0';
                c.at = at(std::string(CancelName) + x.def->name + "_" + mask);
            }
        }
        k_->memo = at("reeve_memo");
        k_->ledger = at("reeve_ledger");
    }

    // A state and a timer are a table of all actors, and by its name a view of the one that runs.
    void tables()
    {
        std::string s = "create schema reeve_own;";
        for (const auto& r: k_->relations) {
            if (r.is == Rel::event) continue;
            const std::string name = quoted_name(r.name());
            std::string cols, names;
            for (const auto& c: r.columns) {
                cols += quoted_name(c.name) + " " + type_name(c.type) + (c.null ? ", " : " not null, ");
                names += (names.empty() ? "" : ", ") + quoted_name(c.name);
            }
            // The key is what ActorBody::key makes of the row; no row has 0.
            s += std::format("create table reeve_own.{}({}reeve_actor bigint not null default current_setting('reeve.actor')::bigint, reeve_row bigint primary key default 0);", name, cols);
            // Rows are mostly looked for by the first column: `where id = $id` does not go over all of the actor's.
            const auto& first = r.columns[0].type;
            const bool plain = first.id != TypeId::jsonb && first.id != TypeId::array;
            s += std::format("create index on reeve_own.{}(reeve_actor{});", name, plain ? ", " + quoted_name(r.columns[0].name) : "");
            s += std::format("create view {} as select {} from reeve_own.{} where reeve_actor = current_setting('reeve.actor')::bigint;", name, names, name);
        }
        k_->setup = std::move(s);
    }

    Expected<void> modules(const std::shared_ptr<const Program>& p)
    {
        if (!k_->modules.emplace(p->module->name, p).second) return {};
        for (const auto& u: p->module->uses) {
            if (u.service || k_->modules.contains(u.name)) continue;
            LOGOS_TRY(const auto q, run_.module(u.name));
            LOGOS_TRY_VOID(modules(q));
        }
        return {};
    }
};

// Whether a value of a type of one version is one of a type of another. A schema is what its fields are, whatever its name.
class Fits {
public:
    Fits(const ActorKind& from, const ActorKind& to): from_(from), to_(to) {}
    bool operator()(const Type& a, const Type& b) { return fits(from_.program->module.get(), a, to_.program->module.get(), b); }

private:
    const ActorKind& from_;
    const ActorKind& to_;
    std::set<std::pair<const Schema*, const Schema*>> met_;

    static bool any(const Type& t) { return !t.given() || t.name == "any"; }
    using In = std::pair<const Module*, const Schema*>;
    static In schema(const ActorKind& k, const Module* m, std::string_view name)
    {
        if (const size_t dot = name.find('.'); dot != std::string_view::npos) {
            const auto u = std::ranges::find(m->uses, name.substr(0, dot), &Use::as);
            const auto p = u == m->uses.end() ? k.modules.end() : k.modules.find(u->name);
            if (p == k.modules.end()) return {};
            m = p->second->module.get();
            name = name.substr(dot + 1);
        }
        const auto s = std::ranges::find(m->schemas, name, &Schema::name);
        return s == m->schemas.end() ? In{} : In{m, &*s};
    }
    bool fits(const Module* ma, const Type& a, const Module* mb, const Type& b)
    {
        if (any(b)) return true;
        if (any(a) || (a.opt && !b.opt) || bool(a.elem) != bool(b.elem)) return false;
        if (a.elem) return fits(ma, *a.elem, mb, *b.elem);
        const auto [in, x] = schema(from_, ma, a.name);
        const auto [to, y] = schema(to_, mb, b.name);
        if (!x || !y) return !x && !y && a.name == b.name;
        if (!met_.emplace(x, y).second) return true;
        for (const auto& f: x->fields) {
            const auto g = std::ranges::find(y->fields, f.name, &SchemaField::name);
            if (g == y->fields.end() ? !y->open : !fits(in, f.type, to, g->type)) return false;
        }
        if (x->open && !y->open) return false;
        return std::ranges::all_of(y->fields, [&](const auto& g) { return std::ranges::contains(x->fields, g.name, &SchemaField::name) || any(g.type) || (g.type.opt && !x->open); });
    }
};
bool same_type(const ActorKind::Column& a, const ActorKind::Column& b) { return a.type.id == b.type.id && a.type.elem == b.type.elem && a.type.mod == b.type.mod; }

// A numeric without its trailing zeros.
Expected<Value> plain(const Value& v, TextPool& pool)
{
    if (v.null || v.type != TypeId::numeric) return v;
    LOGOS_TRY(const auto n, trim_scale(v.n, pool));
    return Value::of_numeric(n);
}

}

std::optional<Fit> fit(const ActorKind& from, size_t relation, const ActorKind& to)
{
    const auto& a = from.relations[relation];
    const int at = to.relation(a.name());
    if (at < 0 || to.relations[size_t(at)].is != a.is) return std::nullopt;
    const auto& b = to.relations[size_t(at)];
    Fit r{size_t(at), {}};
    size_t found = 0;
    Fits fits(from, to);
    for (size_t i = 0; i < b.columns.size(); i++) {
        const auto x = std::ranges::find(a.columns, b.columns[i].name, &ActorKind::Column::name);
        if (x == a.columns.end()) {
            if (!b.columns[i].null) return std::nullopt;
            r.columns.push_back(-1);
            continue;
        }
        const auto n = size_t(x - a.columns.begin());
        if (!same_type(*x, b.columns[i]) || (x->null && !b.columns[i].null) || !fits(a.rel->cols[n].type, b.rel->cols[i].type)) return std::nullopt;
        r.columns.push_back(int(n));
        found++;
    }
    if (found != a.columns.size()) return std::nullopt;
    return r;
}
std::optional<size_t> fit_action(const ActorKind& from, size_t action, const ActorKind& to)
{
    const auto& a = from.actions[action];
    const int at = to.action(a.def->name);
    if (at < 0) return std::nullopt;
    const auto& b = to.actions[size_t(at)];
    Fits fits(from, to);
    if (a.columns.size() != b.columns.size()) return std::nullopt;
    for (size_t i = 0; i < a.columns.size(); i++) {
        if (a.columns[i].name != b.columns[i].name || !same_type(a.columns[i], b.columns[i]) || !fits(a.def->params[i].type, b.def->params[i].type)) return std::nullopt;
    }
    return size_t(at);
}

bool ActorKind::upgrades(std::string_view name) const noexcept { return upgrade && std::ranges::contains(upgrade->params, name, &Param::name); }
int ActorKind::relation(std::string_view name) const noexcept
{
    for (size_t i = 0; i < relations.size(); i++) if (relations[i].name() == name) return int(i);
    return -1;
}
int ActorKind::action(std::string_view name) const noexcept
{
    for (size_t i = 0; i < actions.size(); i++) if (actions[i].def->name == name) return int(i);
    return -1;
}
int ActorKind::action_of(int fn) const noexcept
{
    for (size_t i = 0; i < actions.size(); i++) if (actions[i].fn == fn) return int(i);
    return -1;
}

Expected<std::shared_ptr<const ActorKind>> make_kind(Run& run, std::shared_ptr<const Program> p, int actor) { return Maker(run, std::move(p), actor).make(); }

Expected<Word> word_of(const ActorKind::Column& c, const Value& v, flow::Symbols& symbols)
{
    TextPool pool;
    if (!c.opaque()) {
        LOGOS_TRY(const auto d, to_datalog(c.type.id, v, pool));
        switch (c.kind) {
            case ee::Kind::number: return flow::word_of_int(d.i);
            case ee::Kind::float_: return flow::word_of_real(d.f);
            default: return symbols.intern(d.s);
        }
    }
    LOGOS_TRY(const auto x, plain(v, pool));
    std::vector<uint8_t> bytes{uint8_t(!x.null)};
    if (!x.null) {
        std::vector<uint8_t> row;
        LOGOS_TRY_VOID(catch_as_error([&] { dense::encode(std::span(&c.type, 1), std::span(&x, 1), row); }));
        bytes.insert(bytes.end(), row.begin(), row.end());
    }
    return symbols.intern({reinterpret_cast<const char*>(bytes.data()), bytes.size()});
}

Expected<Value> value_of(const ActorKind::Column& c, Word w, const flow::Symbols& symbols, TextPool& pool)
{
    if (!c.opaque()) {
        switch (c.kind) {
            case ee::Kind::number: {
                const int64_t i = flow::int_of_word(w);
                if (c.type.id == TypeId::int2 || c.type.id == TypeId::int4 || c.type.id == TypeId::int8) {
                    LOGOS_TRY(const int64_t in, check_range(c.type.id, i));
                    return Value::of_int(c.type.id, in);
                }
                return from_datalog(c.type.id, Value::of_int(TypeId::int8, i));
            }
            case ee::Kind::float_: return Value::of_float(c.type.id, flow::real_of_word(w));
            default: {
                const auto s = pool.keep(std::string(symbols.text(w)));
                return from_datalog(c.type.id, Value::of_text(c.type.id == TypeId::numeric ? TypeId::text : c.type.id, s));
            }
        }
    }
    const auto bytes = symbols.text(w);
    if (bytes.empty() || !bytes[0]) return Value::null_of(c.type.id);
    const auto row = pool.keep(std::string(bytes.substr(1)));
    Value v;
    LOGOS_TRY_VOID(dense::decode(std::span(&c.type, 1), {reinterpret_cast<const uint8_t*>(row.data()), row.size()}, std::span(&v, 1)));
    return v;
}

Expected<Value> column_value(const ActorKind::Column& c, const Val& v, TextPool& pool)
{
    if (v.null()) {
        if (!c.null) return fail("22004", std::format("{}: null", c.name), std::format("`{}: ..?` may be one", c.name));
        return Value::null_of(c.type.id);
    }
    if (c.type.id == TypeId::jsonb) return to_jsonb(v, pool);
    LOGOS_TRY(auto x, to_sql(v, pool));
    if (x.type.id == TypeId::unknown) return parse_value(x.v.s, c.type, pool);
    if (x.v.type != c.type.id || x.type.elem != c.type.elem) return cast(x.v, c.type, pool, true);
    return x.v;
}

Expected<Val> program_value(const ActorKind::Column& c, const Type& t, const Value& v)
{
    if (v.null) return Val();
    if (t.name == "actor") {
        const auto id = format(v);
        return actor_value(id ? *id : std::string());
    }
    return from_sql(v, c.type);
}

}
