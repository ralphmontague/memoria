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

// A module's rules that only a machine can run, over relations that are given (docs/deem-reeve-design.md, 7): one is made for each call, of a type
// that the session keeps, and makes one step.

#include "rules_call.hpp"
#include "changes.hpp"
#include "vm_impl.hpp"
#include "../analyze/analyze.hpp"

#include <memoria/sql/errors.hpp>

#include <format>

namespace memoria::sql::reeve {

using flow::Word;

Word rules_word(circuit::Machine& m, const ee::Attr& a, const Value& x)
{
    return a.kind == ee::Kind::symbol ? m.symbols().intern(x.s) : a.kind == ee::Kind::float_ ? flow::word_of_real(x.f) : flow::word_of_int(x.i);
}
Expected<Value> rules_value(const circuit::Machine& m, ee::Kind kind, TypeId t, Word w, TextPool& pool)
{
    return from_datalog(t, kind == ee::Kind::symbol ? Value::of_text(TypeId::text, pool.keep(std::string(m.circuit().symbols().text(w))))
                           : kind == ee::Kind::float_ ? Value::of_float(TypeId::float8, flow::real_of_word(w)) : Value::of_int(TypeId::int8, flow::int_of_word(w)));
}

// A .table that was added, as a query: an `or` of it has a constant of complete_program's, without a quote in it.
static std::string table_query(const DatalogTable& t)
{
    using Null = DatalogTable::Column::Null;
    std::string columns, where;
    for (const auto& c: t.columns) {
        const std::string name = quote_ident_text(c.name);
        columns += (columns.empty() ? "" : ", ") + (c.null == Null::value ? std::format("coalesce({}, {}{}{})", name, c.value->literal_string ? "'" : "", c.value->text, c.value->literal_string ? "'" : "")
                                                                            : name + (c.tells() ? " is null" : ""));
        if (c.null == Null::out || c.null == Null::only) where += (where.empty() ? " where " : " and ") + name + (c.null == Null::only ? " is null" : " is not null");
    }
    return "select " + columns + " from " + (t.schema.empty() ? "" : quote_ident_text(t.schema) + ".") + quote_ident_text(t.name) + where;
}

Expected<std::shared_ptr<const RulesType>> Run::rules_type(const RulesetO& r, int derived, const RulesIn& in)
{
    const auto& read = r.program->rules[size_t(r.rules)];
    std::string key = rules_key(r, derived, in);
    if (read.reads) key += std::format("\4{}", ctx_.st->version());      // which tables they are, and their columns, are in the program; the search path too
    if (const auto it = state_.called.find(key); it != state_.called.end()) return it->second;
    const Rules& def = r.program->module->rules[size_t(r.rules)];
    const auto refused = [&](const std::string& code, Pos at, const std::string& what, const std::string& hint) {
        return fail(code, at ? std::format("rules `{}`, line {}: {}", def.name, line_column(r.program->text, at).first, what) : std::format("rules `{}`: {}", def.name, what), hint);
    };
    auto made = std::make_shared<RulesType>();
    auto text = rules_program(read, in.tables, in.types, size_t(derived));
    if (!text) return refused("42804", text.error().at, text.error().what, text.error().hint);
    made->text = std::move(*text);
    made->before = made->text.size() - read.text.text.size();
    std::optional<CompleteProgram> whole;
    const auto wrong = [&](DatalogError e) {
        if (whole) e = whole->in_source(std::move(e));      // its places are those of the text it was made of
        Found at;
        if (!e.file.empty()) at = found(read.text, e.file, e.loc, 0);
        else if (const size_t n = e.loc.line ? datalog_offset(whole ? whole->source : made->text, e.loc) : 0; n >= made->before) at.at = read.text.place(n - made->before);
        return refused(e.code.empty() ? "0A000" : e.code, at.at, e.what + at.in, e.hint);
    };
    const LibraryTexts none;
    const DatalogLibrary library = library_of(r.program->module->library ? *r.program->module->library : none);
    if (read.reads) {
        TextPool pool;
        std::vector<SqlType> none_given;
        Binder b(*ctx_.st, pool, none_given);
        LOGOS_TRY(auto completed, b.whole_program(made->text, &library, true));
        if (!completed) return wrong(std::move(completed.error()));
        whole = std::move(*completed);
        made->text = whole->text;
    }
    auto view = parse_datalog_view(made->text, &library, true);
    if (!view) return wrong(view.error());
    for (const auto& t: in.tables) {
        auto& types = made->types.emplace_back();
        for (const auto& c: t.types) types.push_back(c.id);
    }
    if (!in.args.empty()) {
        auto& types = made->types.emplace_back();
        for (const auto& c: in.types) types.push_back(c.id);
    }
    // The tables of the database come after those that are given.
    for (size_t i = made->types.size(); i < view->tables.size(); i++) {
        made->types.push_back(whole->types.at(i - (view->tables.size() - whole->types.size())));
        made->reads.push_back(table_query(view->tables[i]));
    }
    if (const auto e = set_table_types(*view, made->types)) return wrong(*e);
    auto m = std::make_unique<circuit::Machine>();
    ee::Program bare = view->program;
    bare.rules.clear();
    for (size_t i = 0; i < bare.rels.size(); i++) bare.rels.change(i).demand = false;       // nobody asks: all is derived
    if (auto d = m->declare(bare); !d) return wrong(datalog_error(d.error()));
    for (const auto& rule: view->program.rules) {
        if (auto a = m->add(rule, view->program.file_of(rule.loc)); !a) return wrong(datalog_error(a.error()));
    }
    LOGOS_TRY(made->type, circuit::MachineType::make(std::move(m)));
    made->view = std::move(*view);
    if (state_.called.size() >= SessionState::MostKept / 10) state_.called.clear();
    return state_.called[key] = std::move(made);
}

Expected<std::unique_ptr<circuit::Machine>> Run::rules_machine(const RulesetO& r, const RulesType& t, const RulesIn& in, TextPool& pool)
{
    auto m = std::make_unique<circuit::Machine>(t.type);
    m->set_poll([this](size_t) { return ctx_.poll_interrupt(); });      // asked seldom enough already: poll() would skip most
    std::vector<Word> words;
    size_t n = 0;
    const auto given = [&](auto&& cell) -> Expected<void> {
        const size_t rel = t.relation(n);
        const auto& attrs = t.decl(rel).attrs;
        words.clear();
        for (size_t i = 0; i < attrs.size(); i++) {
            const Value& v = cell(i);
            if (v.null) return fail("22004", std::format("a null in the column `{}` of `{}`, which is given to rules", t.view.tables[n].columns[i].name, t.view.tables[n].rel), "rules know no null: leave such rows out, `where x is not null`, or give a value, `coalesce(x, ..)`");
            LOGOS_TRY(const Value x, to_datalog(t.types[n][i], v, pool));
            words.push_back(rules_word(*m, attrs[i], x));
        }
        return m->change(rel, words, 1);
    };
    for (const auto& a: r.args) {
        if (a.null()) continue;
        Text q;
        q.text = "select * from ";
        LOGOS_TRY_VOID(relation_text(a, q, false));
        q.text += " x";
        LOGOS_TRY(const auto got, run(q, 0, true));
        const auto& it = got.as<Iter>();
        for (size_t k = 0; k < it.r.rows.size(); k++) { LOGOS_TRY_VOID(given([&](size_t i) { return it.r.rows.cell(k, i); })); }
        n++;
    }
    if (!in.args.empty()) {
        LOGOS_TRY_VOID(given([&](size_t i) { return in.args[i].v; }));
        n++;
    }
    for (const auto& text: t.reads) {
        Text q;
        q.text = text;
        LOGOS_TRY(const auto got, run(q, 0, true));
        const auto& it = got.as<Iter>();
        for (size_t k = 0; k < it.r.rows.size(); k++) { LOGOS_TRY_VOID(given([&](size_t i) { return it.r.rows.cell(k, i); })); }
        n++;
    }
    LOGOS_TRY_VOID(m->step(0));
    return m;
}

Expected<void> Run::rules_rows(const RulesetO& r, int derived, Text& out)
{
    LOGOS_TRY(const auto in, rules_input(r, out.pool));
    LOGOS_TRY(const auto t, rules_type(r, derived, in));
    LOGOS_TRY(const auto m, rules_machine(r, *t, in, out.pool));
    const size_t rel = t->output();
    const auto& attrs = t->decl(rel).attrs;
    SqlRows rows;
    for (const auto& a: attrs) rows.types.push_back(SqlType{datalog_column(a)});
    auto to = std::make_shared<std::vector<std::vector<Value>>>();
    Expected<void> st{};
    m->rows(rel, [&](std::span<const Word> row) {
        auto& cells = to->emplace_back();
        for (size_t i = 0; i < row.size() && st; i++) {
            auto v = rules_value(*m, attrs[i].kind, rows.types[i].id, row[i], out.pool);
            if (v) cells.push_back(*v);
            else st = Unexpected(std::move(v.error()));
        }
    });
    LOGOS_TRY_VOID(std::move(st));
    rows.rows = std::move(to);
    const auto types = rows.types;
    out.held.push_back(std::make_unique<HeldRows>(state_, std::move(rows)));
    out.params.push_back(Value::of_int(TypeId::int8, out.held.back()->number));
    out.types.push_back(SqlType{TypeId::int8});
    out.text += std::format("select * from reeve_rows(${}) as x(", out.params.size());
    const auto& names = r.program->rules[size_t(r.rules)].derived[size_t(derived)].columns;
    for (size_t i = 0; i < types.size(); i++) out.text += (i ? ", " : "") + quote_ident_text(names[i]) + " " + sql_type_name(types[i]);
    out.text += ")";
    return {};
}

}
