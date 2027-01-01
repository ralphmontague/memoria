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

// Why a set of rules gives a row, or does not (docs/reeve-design.md, 11.8): the rules once more
// in a machine, over the same relations, and its search in the rules' bodies
// (docs/datalog-why-design.md).

#include "changes.hpp"
#include "rules_call.hpp"
#include "trace.hpp"
#include "vm_impl.hpp"

#include <memoria/circuit/tell.hpp>
#include <memoria/sql/datalog.hpp>
#include <memoria/sql/errors.hpp>

#include <algorithm>
#include <cctype>
#include <format>
#include <map>

namespace memoria::sql::reeve {

namespace {

using flow::Word;

constexpr size_t MostText = size_t(1) << 20, MostDepth = 100;

Unexpected of_circuit(const Error& e)
{
    const DatalogError d = datalog_error(e);
    return fail(d.code.empty() ? "0A000" : d.code, "rules: " + d.what, d.hint);
}

}

std::string line_told(std::string_view program, Pos pos)
{
    const size_t b = pos ? program.rfind('\n', pos - 1) : std::string_view::npos, from = b == std::string_view::npos ? 0 : b + 1;
    std::string_view l = program.substr(from, std::min(program.find('\n', pos), program.size()) - from);
    while (!l.empty() && std::isspace(uint8_t(l[0]))) l.remove_prefix(1);
    while (!l.empty() && std::isspace(uint8_t(l.back()))) l.remove_suffix(1);
    return std::format("line {}: {}", line_column(program, pos).first, l);
}

Expected<std::string> Run::why(const Val& relation, const Val& row)
{
    if (!relation.is(VT::relation) || !relation.as<RelationO>().rules.is(VT::ruleset)) {
        return fail("42804", std::format("the code's value is {}: one of a set of rules' relations is asked about", kind_of(relation)), "`routes(sql select a, b from road).reach`");
    }
    const auto& of = relation.as<RelationO>();
    const auto& r = of.rules.as<RulesetO>();
    const auto& read = r.program->rules[size_t(r.rules)];
    TextPool pool;
    LOGOS_TRY(const auto in, rules_input(r, pool));
    LOGOS_TRY(const auto t, rules_type(r, of.derived, in));
    LOGOS_TRY(const auto m, rules_machine(r, *t, in, pool));
    const auto& declared = m->declared();
    const size_t args_at = in.args.empty() ? SIZE_MAX : t->relation(in.tables.size());

    // The row asked for: what is not said is open.
    const auto& d = read.derived[size_t(of.derived)];
    const size_t rel = t->output();
    const auto& attrs = t->decl(rel).attrs;
    std::vector<std::optional<Word>> cells(attrs.size());
    if (!row.null()) {
        if (!row.is(VT::doc)) return fail("42804", std::format("a row is a document of columns, and this is {}", kind_of(row)), "`{\"a\": \"x\"}`; a column left out may be anything");
        const auto& given = row.as<DocO>();
        for (size_t i = 0; i < given.v.size(); i++) {
            const auto& name = given.shape->names[i];
            const auto it = std::ranges::find(d.columns, name);
            if (it == d.columns.end()) {
                std::string has;
                for (const auto& x: d.columns) has += (has.empty() ? "" : ", ") + x;
                return fail("42703", std::format("`{}` has no column `{}`", d.name, name), "it has " + has);
            }
            const auto& a = attrs[size_t(it - d.columns.begin())];
            const TypeId is = datalog_column(a);
            LOGOS_TRY(auto x, to_sql(given.v[i], pool));
            if (x.v.null) return fail("22004", std::format("`{}` is null, and rules know no null", name), "leave the column out if it may be anything");
            if (x.v.type != is) { LOGOS_TRY(x.v, cast(x.v, SqlType{is}, pool, true)); }
            LOGOS_TRY(const Value y, to_datalog(is, x.v, pool));
            cells[size_t(it - d.columns.begin())] = rules_word(*m, a, y);
        }
    }
    auto e = m->why_not(rel, cells);
    if (!e) return of_circuit(e.error());
    circuit::Telling told{.declared = declared,
                       .value = [&](std::optional<size_t> relation, size_t column, ee::Kind kind, Word w) -> std::string {
                           const ee::Attr* const a = relation ? &declared.rels[*relation].attrs[column] : nullptr;
                           if (a && !a->record.empty()) return "[..]";
                           const TypeId is = a ? datalog_column(*a) : kind == ee::Kind::symbol ? TypeId::text : kind == ee::Kind::float_ ? TypeId::float8 : TypeId::int8;
                           auto x = rules_value(*m, kind, is, w, pool);
                           if (!x) return "?";
                           auto y = from_sql(*x, SqlType{is});
                           return y ? brief(*y) : "?";
                       },
                       .rule = [&](uint64_t number) -> std::string {
                           const auto place = m->place_of(number);
                           if (!place) return "a rule";
                           const auto of = datalog_error(make_error(ErrorCode::INVALID_ARGUMENT, "{}: ", *place).error());
                           if (!of.file.empty()) {
                               const Found at = found(read.text, of.file, of.loc, 0);
                               return line_told(r.program->text, at.at) + at.in;
                           }
                           return line_told(r.program->text, read.text.place(datalog_offset(t->text, of.loc) - t->before));
                       },
                       .name = [&](size_t relation) -> std::string {
                           const auto& n = declared.rels[relation].name;
                           for (const auto& d: read.derived) if (d.rel == n) return d.name;
                           return n.ends_with('_') && (n == "contains_" || n == "match_") ? n.substr(0, n.size() - 1) : n;
                       },
                       .hidden = [&](size_t relation) { return relation == args_at; }};
    bool cut = false;
    auto out = told.tree(*e, 0, MostDepth, &cut, MostText);
    return cut ? out + "...\n" : out;
}

}
