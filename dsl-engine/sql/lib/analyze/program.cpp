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

// V-a (docs/sql-datalog-views-design.md): a Datalog program in FROM. Its .tables are queries,
// bound as the queries they are; what is the program's own is checked here: the types of the
// columns it reads, the word it needs where one may be NULL, and, at CREATE, its rules.

#include "internal.hpp"
#include "relation.hpp"

#include <memoria/ee/analysis.hpp>
#include <memoria/sql/datalog.hpp>
#include <memoria/sql/errors.hpp>

#include <format>

namespace memoria::sql {

using namespace ast;

namespace {

std::optional<std::pair<ee::Kind, SqlType>> kind_of(TypeId t)
{
    switch (t) {
        case TypeId::int2:
        case TypeId::int4:
        case TypeId::int8: return std::pair(ee::Kind::number, SqlType{TypeId::int8});
        case TypeId::float4:
        case TypeId::float8: return std::pair(ee::Kind::float_, SqlType{TypeId::float8});
        case TypeId::text:
        case TypeId::varchar: return std::pair(ee::Kind::symbol, SqlType{TypeId::text});
        default: return std::nullopt;
    }
}

}

std::optional<ee::Kind> datalog_kind(TypeId t)
{
    const auto k = kind_of(t);
    return k ? std::optional(k->first) : std::nullopt;
}

bool is_program(QueryRef q)
{
    return q && q.op() == SetOp::none && !q.is_values() && q.from().size() == 1 && q.from()[0].kind() == RangeKind::program;
}

// Whether a column of a .table is never NULL: a table's NOT NULL, a column of a Datalog view.
// Of an SQL view's nothing says so.
bool Binder::never_null(RangeRef rel, std::string_view column) const
{
    const auto key = st_.catalog().resolve(rel.schema(), rel.name());
    if (key.empty()) return false;
    if (const auto t = st_.catalog().table(key)) {
        if (t->matview()) return t->mv_query && is_program(*t->mv_query);
        const int c = t->find(std::string(column));
        return c >= 0 && t->cols[size_t(c)].not_null;
    }
    const View* v = st_.catalog().view(key);
    return v && is_program(*v->query);
}

Expected<RExpr> Binder::program(RangeRef t)
{
    if (locking_) return sql_error("0A000", "FOR UPDATE and FOR SHARE cannot lock the rows of a Datalog program");
    // An error at a place of the program's text: the statement's, but in a view (its text is not the statement's).
    auto refused = [&](std::string_view code, std::string message, std::string_view hint, Pos at) -> Unexpected {
        auto e = sql_error_detail_hint(code, std::move(message), "", hint);
        return at && !view_depth_ ? Unexpected(with_position(std::move(e.error()), at)) : std::move(e);
    };
    const std::string text = t.program_text();
    std::vector<RExpr> inputs;
    std::vector<std::vector<ee::Kind>> kinds;
    for (const auto& in: t.program_inputs()) {
        from_sub_.push_back(depth_);
        auto bound = query(in.query, nullptr, nullptr);   // it sees no column of a query around the program
        from_sub_.pop_back();
        LOGOS_TRY(auto plan, std::move(bound));
        LOGOS_TRY(plan, unknowns_as_text(plan));
        const RangeRef rel = in.query.from()[0];
        std::vector<SExpr> cols;
        std::vector<ee::Kind> ks;
        bool same = true;
        for (size_t i = 0; i < in.query.items().size(); i++) {
            ExprRef col = in.query.items()[i].expr();
            if (col.kind() == EK::func) col = col.args()[0];
            const SqlType ty = plan->get_types()[i];
            const auto k = kind_of(ty.id);
            if (!k) {
                return refused("0A000", std::format("column \"{}\" of \"{}\" is {}, which a Datalog program cannot read yet", col.text(), rel.name(), tname(ty)),
                               "It reads integers, real, double precision, text and varchar: make a view that casts the column to one of them, and name the view.",
                               col.pos());
            }
            if (i < in.words.size() && in.words[i] == '-' && !never_null(rel, col.text())) {
                return refused("42P16", std::format("column \"{}\" of \"{}\" may be NULL, and Datalog has no NULL", col.text(), rel.name()),
                               std::format("Say what a NULL means: \"{0} or <constant>\" puts the constant in its place, \"{0} not null\" leaves such rows out.", col.text()),
                               col.pos());
            }
            LOGOS_TRY(auto x, coerce(colref(int(i), ty), k->second));
            same = same && ty.id == k->second.id;
            cols.push_back(std::move(x));
            ks.push_back(k->first);
        }
        if (!same) plan = make::project(std::move(plan), std::move(cols), plan->get_names());
        inputs.push_back(std::move(plan));
        kinds.push_back(std::move(ks));
    }
    if (!view_depth_) {
        // Its rules: what is wrong is said here, with its place, not when it runs.
        auto v = parse_datalog_view(text);
        if (v) {
            for (size_t i = 0; i < kinds.size() && i < v->tables.size(); i++) set_table_kinds(*v, i, kinds[i]);
            if (auto a = ee::analyse(std::move(v->program)); !a) v = std::unexpected(datalog_error(a.error()));
        }
        if (!v) {
            const DatalogError& e = v.error();
            const Pos at = e.loc.line ? Pos(place_in_statement(text, datalog_offset(text, e.loc), t.program_at(), t.program_quote())) : t.pos();
            return refused(e.code, e.what, e.hint, t.program_at() ? at : 0);
        }
    }
    std::vector<SqlType> types;
    for (const char k: std::string_view(t.program_kinds())) {
        types.push_back(SqlType{k == 'n' ? TypeId::int8 : k == 'f' ? TypeId::float8 : TypeId::text});
    }
    return make::program(text, inputs, std::move(types), t.program_cols().strings());
}

}   // namespace memoria::sql
