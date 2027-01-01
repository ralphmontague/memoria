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
#include "program_query.hpp"
#include "relation.hpp"

#include <memoria/ee/analysis.hpp>
#include <memoria/sql/datalog_names.hpp>
#include <memoria/sql/parser.hpp>
#include <memoria/sql/errors.hpp>

#include <format>

namespace memoria::sql {

using namespace ast;

namespace {

// What a column's value is made for a program.
SqlType program_type(TypeId t)
{
    if (!datalog_domain(t).empty()) return SqlType{t};
    const auto k = datalog_kind(t);
    return SqlType{k == ee::Kind::number ? TypeId::int8 : k == ee::Kind::float_ ? TypeId::float8 : TypeId::text};
}

// The sets of a table's columns that tell its rows apart, by their places among those that the program reads.
// (A column that is read as it is has no NULL in the rows that are read, so that a UNIQUE key is enough.)
std::vector<std::vector<size_t>> keys_of(StoreAccess& st, const RExpr& plan)
{
    const RExpr join = plan->get_kind() == PK::project ? plan->get_in() : RExpr();
    if (!join || !make::is_block(join) || join->get_inputs().size() != 1) return {};
    const RExpr from = join->get_inputs()[0];
    std::vector<std::vector<size_t>> has;
    if (const Table* const t = make::table_of(from)) {
        for (const UniqueKey& u: t->uniques) {
            const Index* const ix = u.index ? st.catalog().index(rel_key(t->schema, u.name)) : nullptr;
            if (u.index ? ix && ix->valid : !u.invalid) has.emplace_back(u.cols.begin(), u.cols.end());     // of a partitioned table: in each partition
        }
    }
    else has = keys_of(st, from);           // a view of a table's columns
    const std::vector<SExpr> columns = plan->get_exprs();
    std::vector<std::vector<size_t>> r;
    for (auto& key: has) {
        const bool whole = std::ranges::all_of(key, [&](size_t& c) {
            const auto at = std::ranges::find_if(columns, [&](const SExpr& e) { return e->get_kind() == BK::column && size_t(e->get_index()) == c; });
            c = size_t(at - columns.begin());
            return at != columns.end();
        });
        if (whole) r.push_back(std::move(key));
    }
    return r;
}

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

// The relation that a program's text names, by the rules of any name in FROM.
Expected<std::optional<FoundRelation>> Binder::catalog_relation(const std::string& schema, const std::string& name)
{
    FoundRelation r;
    const auto quoted = [](std::string_view n) {        // a word of SQL too
        std::string q = "\"";
        for (const char c: n) q += c == '"' ? std::string("\"\"") : std::string(1, c);
        return q + '"';
    };
    const std::string text = "SELECT * FROM " + (schema.empty() ? "" : quoted(schema) + ".") + quoted(name);
    LOGOS_TRY(const auto stmts, parse_sql(text));
    const QueryH q = statement_query(*stmts.at(0));
    const RangeRef rel = (*q).from()[0];
    const bool cte = cte_of(rel);
    const std::string key = cte ? std::string() : st_.catalog().resolve(schema, name);
    if (!cte && key.empty()) return std::nullopt;
    if (const auto t = cte ? nullptr : st_.catalog().table(key)) {
        for (const auto& c: t->cols) r.columns.push_back({c.name, c.type.id, tname(c.type), c.not_null});
        for (const auto& u: t->uniques) {
            if (u.primary) r.key.assign(u.cols.begin(), u.cols.end());
        }
        return r;
    }
    // Its columns are asked for: nothing of it is read yet, so nobody's rights are, and no record.
    auto* const record = std::exchange(resolutions, nullptr);
    const size_t needs = perms.size();
    from_sub_.push_back(depth_);
    auto bound = query(*q, nullptr, nullptr);
    from_sub_.pop_back();
    resolutions = record;
    perms.resize(std::min(perms.size(), needs));
    LOGOS_TRY(const auto plan, std::move(bound));
    const auto& names = plan->get_names();
    const auto& types = plan->get_types();
    for (size_t i = 0; i < names.size(); i++) {
        const SqlType ty = types[i];
        const std::string name(names[i]);
        r.columns.push_back({name, ty.id == TypeId::unknown ? TypeId::text : ty.id, tname(ty), !cte && never_null(rel, name)});
    }
    return r;
}

Expected<std::expected<CompleteProgram, DatalogError>> Binder::whole_program(std::string_view source, const DatalogLibrary* library, bool sides, std::string_view view)
{
    const auto in = doc_.scope(st_);
    return complete_program(source, view, [this](const std::string& s, const std::string& n) { return catalog_relation(s, n); }, library, sides);
}

Expected<const Binder::Completed*> Binder::completed(RangeRef t)
{
    if (const auto it = completed_.find(t.id()); it != completed_.end()) return &it->second;
    const std::string source = t.program_text();
    LOGOS_TRY(auto made, complete_program(source, defines, [this](const std::string& s, const std::string& n) { return catalog_relation(s, n); }));
    if (!made) {
        const DatalogError& e = made.error();
        const Pos at = !t.program_at() ? 0 : e.loc.line ? Pos(place_in_statement(source, datalog_offset(source, e.loc), t.program_at(), t.program_quote())) : t.pos();
        auto r = sql_error_detail_hint(e.code, e.what, "", e.hint);
        return at ? Unexpected(with_position(std::move(r.error()), at)) : std::move(r);
    }
    std::string quote = "$program$";
    for (int i = 0; made->text.contains(quote); i++) quote = std::format("$program{}$", i);
    LOGOS_TRY(const auto stmts, parse_sql("DATALOG " + quote + made->text + quote));
    const QueryH q = stmts.size() == 1 ? statement_query(*stmts[0]) : QueryH();
    if (!q || !is_program(*q) || (*q).from()[0].program_kinds().empty()) return sql_error("XX000", "a program that was completed still lacks something: " + made->text);
    return &completed_.emplace(t.id(), Completed{q, std::make_shared<const CompleteProgram>(std::move(*made))}).first->second;
}

Expected<RExpr> Binder::program(RangeRef written)
{
    if (locks_.range) return sql_error("0A000", "FOR UPDATE and FOR SHARE cannot lock the rows of a Datalog program");
    const Completed* whole = nullptr;
    if (std::string_view(written.program_kinds()).empty()) {
        LOGOS_TRY(whole, completed(written));
        if (resolutions) resolutions->programs[written.id()] = whole->query;
    }
    const RangeRef t = whole ? (*whole->query).from()[0] : written;
    // A place in the completed text as one in the statement's; 0: in what was added.
    auto place = [&](Pos at) -> Pos {
        if (!whole || !at) return at;
        const std::string& source = whole->made->source;
        const ee::Loc l = whole->made->in_source(DatalogError{place_of(whole->made->text, size_t(at) - t.program_at()), {}, {}, {}}).loc;
        return l.line && written.program_at() ? Pos(place_in_statement(source, datalog_offset(source, l), written.program_at(), written.program_quote())) : 0;
    };
    // An error at a place of the program's text: the statement's, but in a view (its text is not the statement's).
    auto refused = [&](std::string_view code, std::string message, std::string_view hint, Pos at) -> Unexpected {
        auto e = sql_error_detail_hint(code, std::move(message), "", hint);
        return at && !view_depth_ ? Unexpected(with_position(std::move(e.error()), at)) : std::move(e);
    };
    const std::string text = t.program_text();
    std::vector<RExpr> inputs, plain;            // as the program's engine reads them, and as they are
    std::vector<std::vector<TypeId>> kinds;
    for (const auto& in: t.program_inputs()) {
        from_sub_.push_back(depth_);
        auto bound = query(in.query, nullptr, nullptr);   // it sees no column of a query around the program
        from_sub_.pop_back();
        if (!bound && whole) {
            const Pos at = place(Pos(sql_position(bound.error())));
            auto e = placeless(std::move(bound.error()));
            return Unexpected(at ? with_position(std::move(e), at) : std::move(e));
        }
        LOGOS_TRY(auto plan, std::move(bound));
        LOGOS_TRY(plan, unknowns_as_text(plan));
        plain.push_back(plan);
        const RangeRef rel = in.query.from()[0];
        std::vector<SExpr> cols;
        std::vector<TypeId> ks;
        bool same = true;
        for (size_t i = 0; i < in.query.items().size(); i++) {
            ExprRef col = in.query.items()[i].expr();
            if (col.kind() != EK::column) col = col.args()[0];      // coalesce(column, constant), column IS NULL
            const SqlType ty = plan->get_types()[i];
            if (!datalog_kind(ty.id)) {
                return refused("0A000", std::format("column \"{}\" of \"{}\" is {}, which a Datalog program cannot read yet", col.text(), rel.name(), tname(ty)),
                               "It reads integers, real, double precision, numeric, text, varchar, boolean, uuid, dates, times and timestamps: make a view that casts "
                               "the column to one of them, and name the view.",
                               place(col.pos()));
            }
            if (i < in.words.size() && in.words[i] == '-' && !never_null(rel, col.text())) {
                return refused("42P16", std::format("column \"{}\" of \"{}\" may be NULL, and Datalog has no NULL", col.text(), rel.name()),
                               std::format("Say what a NULL means: \"{0} or <constant>\" puts the constant in its place, \"{0} not null\" leaves such rows out.", col.text()),
                               place(col.pos()));
            }
            const SqlType to = program_type(ty.id);
            LOGOS_TRY(auto x, coerce(colref(int(i), ty), to));
            if (to.id == TypeId::numeric) x = call(Fn::trim_scale, to, {std::move(x)});      // 1.0 and 1.00 are one value
            same = same && ty.id == to.id && to.id != TypeId::numeric;
            cols.push_back(std::move(x));
            ks.push_back(to.id);
        }
        if (!same) plan = make::project(std::move(plan), std::move(cols), plan->get_names());
        inputs.push_back(std::move(plan));
        kinds.push_back(std::move(ks));
    }
    // Its rules: what is wrong is said here, with its place, not when it runs.
    std::optional<ee::Analysed> rules;
    int output = -1;
    std::vector<int> tables;
    auto v = parse_datalog_view(text);
    if (v) {
        output = v->output;
        for (const auto& x: v->tables) tables.push_back(v->program.find_rel(x.rel));
        if (auto wrong = set_table_types(*v, kinds)) v = std::unexpected(std::move(*wrong));
        else if (auto a = ee::analyse(std::move(v->program)); !a) v = std::unexpected(datalog_error(a.error()));
        else rules = std::move(*a);
    }
    if (!v && !view_depth_) {
        const DatalogError& e = v.error();
        const Pos at = e.loc.line ? place(Pos(place_in_statement(text, datalog_offset(text, e.loc), t.program_at(), t.program_quote()))) : 0;
        return refused(e.code, e.what, e.hint, written.program_at() ? (at ? at : written.pos()) : 0);
    }
    const std::vector<std::string> names = t.program_cols().strings();
    std::optional<std::vector<int>> reads;
    if (rules && !programs_whole && !programs_by_engine.load(std::memory_order_relaxed)) reads = ProgramQuery::reads(*rules, output, {tables.begin(), tables.end()}, recursion_by_query.load(std::memory_order_relaxed));
    if (reads) {
        std::vector<ProgramQuery::Input> in;
        for (size_t i = 0; i < tables.size(); i++) {
            in.push_back({tables[i], plain[i], keys_of(st_, plain[i])});
        }
        ProgramQuery q(st_, *rules, std::move(*reads), std::move(in), {[this](SExpr e, SqlType to) { return coerce(std::move(e), to); }, [this](std::string_view s) {
            return constant(Value::of_text(TypeId::text, pool_.keep(std::string(s))), SqlType{TypeId::text});
        }, [this] { return next_cte_++; }});
        return q.rows(output);
    }
    std::vector<SqlType> types;
    for (const char k: std::string_view(t.program_kinds())) {
        types.push_back(SqlType{datalog_type(k)});
    }
    return make::program(text, inputs, std::move(types), names);
}

}   // namespace memoria::sql
