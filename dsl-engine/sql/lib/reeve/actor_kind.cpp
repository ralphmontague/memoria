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

#include <memoria/ee/analysis.hpp>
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

constexpr std::string_view CancelName = "reeve_cancel_", Texts = "sys_program";

std::string in_quotes(std::string_view s)
{
    std::string r = "\"";
    for (char c: s) {
        if (c == '"' || c == '\\') r += '\\';
        if (c == '\n') r += "\\n";
        else if (c == '\t') r += "\\t";
        else if (c == '\r') r += "\\r";
        else r += c;
    }
    return r + "\"";
}

// A constant of the module as Datalog writes one; none: it has no such value.
std::optional<std::string> literal(const Val& v)
{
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
        case VT::text: return in_quotes(v.text());
        case VT::scalar: {
            const auto& s = v.as<ScalarO>();
            if (s.type.id == TypeId::interval) {
                if (s.v.iv.months) return std::nullopt;
                return number(std::to_string(s.v.iv.us + int64_t(s.v.iv.days) * 86400 * USECS_PER_SEC));
            }
            if (!datalog_kind(s.type.id)) return std::nullopt;
            const auto t = format(s.v);
            return t ? std::optional(in_quotes(*t)) : std::nullopt;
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

void timed(ee::Attr& a)
{
    a.domain = std::string(datalog_domain(TypeId::timestamptz));
    a.type_name = a.domain;
}

void declare(ee::Program& own, const std::string& name, ee::RelKind is, std::vector<ee::Attr> cols)
{
    ee::RelDecl d;
    d.name = name;
    d.is = is;
    d.hidden = true;
    d.attrs = std::move(cols);
    own.rels.push_back(std::move(d));
}

// What a rule's head says of an action.
void head(const ActorKind& k, ee::Atom& h, ee::Program& own, const std::function<void(std::string what, std::string hint)>& error)
{
    const int i = k.action(h.rel);
    if (i < 0 && k.relation(h.rel) < 0 && (h.rel == "reply" || h.rel == "reject")) {
        error(std::format("rules: `{}` belongs to a handler", h.rel), "`on event(..) { .. }` gives the answer, and may refuse the message");
    }
    if (i < 0) return;
    const auto& x = k.actions[size_t(i)];
    if (h.change == '+') return error(std::format("rules: `{}` is an action: it is ordered by `{}(..) :- ..`", h.rel, h.rel), {});
    if (h.change != '-') return;
    std::vector<ee::ExprPtr> args;
    std::vector<ee::Attr> cols;
    std::string mask;
    for (size_t k = 0; k < h.args.size(); k++) {
        const bool given = h.args[k]->op != ee::ExprOp::unnamed;
        mask += given ? '1' : '0';
        if (!given) continue;
        args.push_back(h.args[k]);
        cols.push_back(rule_attr(x.columns[k].name, x.def->params[k].type));
    }
    const std::string name = std::string(CancelName) + h.rel + "_" + mask;
    if (own.find_rel(name) < 0) declare(own, name, ee::RelKind::action, std::move(cols));
    h.rel = name;
    h.change = 0;
    h.args = std::move(args);
}

// The rules as the machine takes them, with what they declare and derive, SQL's types looked at; none: there are errors. `declared`: what the machine
// has; `own`: what no rule can name.
std::optional<ee::Program> fit_rules(const ActorKind& k, RulesRead& read, const ee::Program& declared, ee::Program& own, Pos otherwise, std::vector<Diag>& errors)
{
    const size_t before = errors.size();
    const auto files = read.program.texts;
    const auto found_at = [&](ee::Loc l) { return found(read.text, l.text ? std::string_view(files[l.text - 1]) : std::string_view(), l, otherwise); };
    for (auto& r: read.program.rules) {
        const ee::Loc at = r.head.loc;
        head(k, r.head, own, [&](std::string what, std::string hint) { errors.push_back({found_at(at).at, std::move(what), std::move(hint)}); });
    }
    if (errors.size() > before) return std::nullopt;
    std::vector<ee::RelDecl> known;
    for (ee::RelDecl d: declared.rels) {
        // The step's time and a row's are times.
        if (d.name == "now") timed(d.attrs[0]);
        if (ee::is_dates(d.name)) timed(d.attrs[d.attrs.size() - 2]);
        known.push_back(std::move(d));
    }
    for (const auto& d: own.rels) known.push_back(d);
    ee::RelDecl over;                 // the machine has it when a relation with a key is declared, and says what is wrong without one
    over.name = Over;
    over.attrs = {{"above", ee::Kind::symbol, "symbol", ""}, {"below", ee::Kind::symbol, "symbol", ""}};
    known.push_back(std::move(over));
    auto derived = derived_relations(read, known);
    if (!derived) {
        errors.push_back({derived.error().at, "rules: " + derived.error().what, derived.error().hint});
        return std::nullopt;
    }
    DatalogView types;                // the program as whoever knows SQL's types looks at it
    types.program = std::move(read.program);
    for (size_t i = 0; i < types.program.rels.size(); i++) {
        if (ee::is_dates(types.program.rels[i].name)) timed(types.program.rels.change(i).attrs.end()[-2]);
    }
    for (const auto& d: *derived) types.program.rels.push_back(d);
    ee::Program more = types.program;
    for (const auto& d: known) types.program.rels.push_back(d);
    if (auto e = set_table_types(types, {}, true)) {
        const Found at = found_at(e->loc);
        errors.push_back({at.at, "rules: " + e->what + at.in, e->hint});
        return std::nullopt;
    }
    more.rules = std::move(types.program.rules);
    return more;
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
    ee::Program own_;                 // relations of the machine that no rule can name

    void error(Pos at, std::string what, std::string hint = {}) { errors_.push_back({at, std::move(what), std::move(hint)}); }

    Expected<ActorKind::Column> column(const std::string& name, const Type& t)
    {
        ActorKind::Column c;
        c.name = name;
        c.null = t.opt || !t.given() || t.name == "any";
        if (t.name == "actor") c.type = SqlType{TypeId::uuid};
        else { LOGOS_TRY(c.type, run_.type_of_column(p_, t)); }
        const ee::Attr a = rule_attr(name, t);
        c.fact = t.fact;
        c.kind = c.fact ? ee::Kind::symbol : a.kind;
        c.domain = a.domain;
        return c;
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
            if (r.denies) {
                x.other = int(k_->relations.size()) - 1;
                k_->relations.back().other = int(k_->relations.size());
                x.by_rules = k_->relations.back().by_rules = true;       // two of them are one state of the machine, which has the last word
            }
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
            if (!f.within.empty()) {
                TextPool pool;
                auto v = parse_value(f.within, SqlType{TypeId::interval}, pool);
                const int64_t us = !v || v->iv.months ? 0 : v->iv.us + int64_t(v->iv.days) * 86400 * USECS_PER_SEC;
                if (us <= 0) error(f.pos, std::format("`within \"{}\"` is no time that passes", f.within), "write `within \"5 minutes\"`; a month is of no certain length");
                x.within = us;
            }
            k_->actions.push_back(std::move(x));
        }
        declare(own_, "reeve_memo", ee::RelKind::state, {{"key", ee::Kind::number, "number", ""}, {"value", ee::Kind::number, "number", ""}});
        declare(own_, "reeve_ledger", ee::RelKind::state, {{"id", ee::Kind::number, "number", ""}, {"body", ee::Kind::symbol, "symbol", ""}});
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
    Expected<std::optional<RulesRead>> read(const ee::Program& known)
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
        const LibraryTexts none;
        const DatalogLibrary library = library_of(p_.module->library ? *p_.module->library : none);
        auto read = read_rules(std::move(all), a_.rules[0].pos, &known, &library);
        if (!read) {
            error(read.error().at, read.error().what, read.error().hint);
            return std::optional<RulesRead>{};
        }
        return std::optional(std::move(*read));
    }

    Expected<void> rules()
    {
        std::optional<RulesRead> read;
        std::vector<std::string> files;
        const auto file_of = [&](ee::Loc l) { return l.text ? std::string_view(files[l.text - 1]) : std::string_view(); };
        const auto found_at = [&](std::string_view file, ee::Loc l) { return read ? found(read->text, file, l, a_.pos) : Found{a_.pos, {}}; };
        auto place = [&](ee::Loc l) { return found_at(file_of(l), l).at; };
        const auto wrong = [&](const Error& e) {
            const DatalogError x = datalog_error(e);
            const Found at = found_at(x.file, x.loc);
            error(at.at, "rules: " + x.what + at.in, x.hint);
        };
        auto machine = std::make_unique<circuit::Machine>();
        if (auto r = machine->declare(actor_relations(*p_.module, a_)); !r) {
            wrong(r.error());
            return {};
        }
        // The text is read with what the machine has: its relations and the actor's.
        LOGOS_TRY(read, this->read(machine->declared()));
        if (!errors_.empty()) return {};
        ee::Program more;             // what the rules declare
        std::vector<ee::Rule> rules;
        if (read) {
            files = read->program.texts;
            for (const auto& r: read->program.rules) {
                if (const int i = k_->relation(r.head.rel); i >= 0) k_->relations[size_t(i)].by_rules = true;
            }
            auto fitted = fit_rules(*k_, *read, machine->declared(), own_, a_.pos, errors_);
            if (!fitted) return {};
            more = std::move(*fitted);
            rules = std::exchange(more.rules, {});
        }
        circuit::set_value_text(datalog_text);
        more.file = "rules";
        for (const auto& d: own_.rels) more.rels.push_back(d);
        if (auto r = machine->declare(more); !r) {
            wrong(r.error());
            return {};
        }
        for (const auto& r: rules) {
            auto added = machine->add(r, r.loc.text ? files[r.loc.text - 1] : "rules");
            if (!added) wrong(added.error());
        }
        if (!errors_.empty()) return {};
        if (machine->declared().find_rel("sys_budget") >= 0 && machine->declared().find_rel("sys_refused") < 0) {
            ee::Program told;         // why one is refused, which the body asks for
            for (const auto& d: ee::relations_with("sys_refused")) told.add_rel(d);
            if (auto r = machine->declare(told); !r) return Unexpected(std::move(r.error()));
        }
        k_->texts = machine->declared().find_rel(Texts) >= 0;
        if (k_->texts) for (auto& r: k_->relations) r.by_rules = true;          // a text may change any
        places(*machine);
        auto type = circuit::MachineType::make(std::move(machine));
        if (!type) return Unexpected(std::move(type.error()));
        k_->type = std::move(*type);
        if (read) k_->text = std::move(read->text);
        return {};
    }

    void places(const circuit::Machine& m)
    {
        const auto& d = m.declared();
        auto at = [&](const std::string& n) { return size_t(d.find_rel(n)); };
        // What is known not to be so stands after the open state.
        for (auto& r: k_->relations) r.at = r.rel->denies ? at(k_->relations[size_t(r.other)].name()) + 1 : at(r.name());
        for (auto& x: k_->actions) {
            x.at = at(x.def->name);
            x.failed = at(x.def->name + std::string(Failed));
            if (x.def->once) x.unknown = at(x.def->name + std::string(Unknown));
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
    if (a.rel->denies != b.rel->denies) return std::nullopt;       // one is an open state's, the other a state of its own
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
std::optional<ActorKind::Cancel> ActorKind::cancel(std::string_view relation) const
{
    const size_t mask = relation.rfind('_');
    if (!relation.starts_with(CancelName) || mask < CancelName.size()) return std::nullopt;
    const int i = action(relation.substr(CancelName.size(), mask - CancelName.size()));
    if (i < 0) return std::nullopt;
    Cancel c{size_t(i), {}};
    for (const char g: relation.substr(mask + 1)) c.given.push_back(g == '1');
    return c;
}

Expected<ee::Program> ActorKind::read(std::string_view text, const std::string& file, const ee::Program& declared) const
{
    std::vector<Diag> errors;
    const auto refused = [&](const Diag& d) {
        const auto [line, column] = line_column(text, d.pos);
        std::string_view what = d.what;
        if (what.starts_with("rules: ")) what.remove_prefix(7);
        return make_error(ErrorCode::INVALID_ARGUMENT, "{}:{}:{}: {}{}", file, line, column, what, d.hint.empty() ? "" : " (" + d.hint + ")");
    };
    const LibraryTexts none;
    const DatalogLibrary library = library_of(program->module->library ? *program->module->library : none);
    auto read = read_rules(RulesText{std::string(text), {{0, 0, false}}}, 0, &declared, &library, file);
    if (!read) return refused({read.error().at, read.error().what, read.error().hint});
    check_relations(*read, {}, 0, declared, *program->module, &actor(), errors);
    if (!errors.empty()) return refused(errors[0]);
    ee::Program own;
    auto fitted = fit_rules(*this, *read, declared, own, 0, errors);
    if (!fitted) return refused(errors[0]);
    for (const auto& d: own.rels) fitted->rels.push_back(d);
    return std::move(*fitted);
}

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

std::string cell_text(const ActorKind& kind, const circuit::Machine& m, std::optional<size_t> relation, size_t i, ee::Kind is, Word w)
{
    ActorKind::Column c;
    c.kind = is;
    c.type = SqlType{is == ee::Kind::symbol ? TypeId::text : is == ee::Kind::float_ ? TypeId::float8 : TypeId::int8};
    if (relation) {
        const auto& d = m.declared().rels[*relation];
        ee::Attr a = d.attrs[i];
        if (d.name == "now" || (ee::is_dates(d.name) && i + 2 == d.attrs.size())) timed(a);
        if (a.record == ee::Program::FACT) return fact_text(kind, m, w);
        if (const auto own = std::ranges::find(kind.relations, *relation, &ActorKind::Relation::at); own != kind.relations.end()) c = own->columns[i];
        else {
            c.domain = a.domain;
            if (!a.record.empty()) return "[..]";
            c.type = SqlType{datalog_column(a)};
        }
    }
    TextPool pool;
    const auto v = value_of(c, w, m.circuit().symbols(), pool);
    if (!v || v->null) return "null";
    const auto shown = from_sql(*v, c.type);
    if (!c.opaque() && shown) {
        if (auto t = literal(*shown)) return std::move(*t);
    }
    const auto text = format(*v);
    return text ? in_quotes(*text) : "null";
}

std::string name_in_fact(const ee::RelDecl& d) { return d.name.starts_with("not ") ? "!" + d.name.substr(4) : d.name; }

std::string row_text(const ActorKind& kind, const circuit::Machine& m, size_t relation, std::span<const Word> row)
{
    const auto& d = m.declared().rels[relation];
    std::string r = name_in_fact(d) + "(";
    for (size_t i = 0; i < row.size(); i++) r += (i ? ", " : "") + cell_text(kind, m, relation, i, d.attrs[i].kind, row[i]);
    return r + ")";
}

std::string fact_text(const ActorKind& kind, const circuit::Machine& m, Word fact)
{
    const auto& records = m.circuit().records();
    const auto name = records.field(fact, 0);
    if (!name) return "nil";
    const std::string is(m.circuit().symbols().text(name->word)), of = is.starts_with('!') ? is.substr(1) : is;
    const int at = m.declared().find_rel(of);
    std::string r = is + "(";
    for (size_t i = 0;; i++) {
        const auto field = records.field(fact, i + 1);
        if (!field) return r + ")";
        r += (i ? ", " : "") + cell_text(kind, m, at < 0 ? std::nullopt : std::optional(size_t(at)), i, field->kind, field->word);
    }
}

Expected<std::vector<ee::Rule>> facts_of(const circuit::Machine& m, const std::string& text)
{
    std::string s = text;
    const auto blank = [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
    while (!s.empty() && blank(s.back())) s.pop_back();
    if (!s.ends_with('.')) s += '.';
    const auto refused = [&](const DatalogError& e) {
        return fail(e.code.empty() ? "42601" : e.code, std::format("{}: {}", text, e.what), e.hint.empty() ? "a fact is as rules write it: `hot(\"kitchen\").`" : e.hint);
    };
    const auto& known = m.declared();
    auto p = parse_datalog(s, "fact", &known, nullptr, true);
    if (!p) return refused(datalog_error(p.error()));
    DatalogView v;
    v.program.rules = std::move(p->rules);
    if (!p->rels.empty() || std::ranges::any_of(v.program.rules, [](const ee::Rule& r) { return !r.body.empty(); })) {
        return refused({{}, "this is no fact", "42601", {}});
    }
    for (const ee::RelDecl& d: known.rels) v.program.rels.push_back(d);
    if (const int at = known.find_rel("now"); at >= 0) timed(v.program.rels.change(size_t(at)).attrs[0]);
    for (const auto& r: v.program.rules) {
        const int at = known.find_rel(r.head.rel);
        if (at < 0 || known.rels[size_t(at)].hidden) return refused({{}, std::format("there is no relation `{}`", r.head.rel), "42P01", "the actor's states, events and actions have names here, and what its rules declare"});
    }
    if (auto e = set_table_types(v, {}, true)) return refused(*e);
    return std::move(v.program.rules);
}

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
