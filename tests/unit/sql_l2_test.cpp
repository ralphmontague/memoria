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

// M4 B1 (docs/sql-binder-writ-design.md): L2's items for expressions, and their law: every
// expression of every statement of the PostgreSQL regression inputs (tests/pgdiff/inputs),
// written as L2 (l3::l2_of) and read back (l3::l2_to_ast), is itself, positions included.
// B3b: so is every query (its subqueries' too, and an expression's).

#include "../../dsl-engine/sql/lib/analyze/analyze.hpp"
#include "../../dsl-engine/sql/lib/analyze/expr_builder.hpp"
#include "../../dsl-engine/sql/lib/analyze/l3.hpp"
#include "../../dsl-engine/sql/lib/front/front.hpp"
#include "../../dsl-engine/sql/lib/ir/l3_ir.hpp"
#include "sql_corpus.hpp"

#include <memoria/sql/errors.hpp>
#include <memoria/sql/parser.hpp>

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <map>
#include <sstream>
#include <string>

namespace {

using namespace memoria::sql;
using EK = ast::EK;

// ---- every expression of a statement (its roots: a subexpression is its root's)

// M4 B2c2c: the parse as ASTs (lower_writes_l2 off), for the laws that read them so.
struct AstParse {
    AstParse() { lower_writes_l2 = false; }
    ~AstParse() { lower_writes_l2 = true; }
};

struct Roots {
    std::function<void(ExprRef)> on;
    // B3b: a statement's queries not inside another query (an expression's subquery is
    // its expression's).
    std::function<void(QueryRef)> on_query;
    int depth = 0;

    void expr(ExprRef e)
    {
        if (!e) return;
        if (e.kind() == EK::func && !e.op().empty() && uint8_t(e.op()[0]) < 0x20) {
            // UPDATE's targets as the parse writes them ("\x01array_set", "\x01field_set",
            // "\x01multiassign", "\x01set_error"; a control character first, the
            // literal's \x01a one character): B4's items; their operands are
            // expressions, an array_set's subscripts (args from 2) their bounds.
            const auto as = e.args();
            for (size_t i = 0; i < as.size(); i++) {
                const ExprRef a = as[i];
                if (a && e.op() == "\x01array_set" && i >= 2 && a.kind() == EK::subscript) exprs(a.args());
                else expr(a);
            }
            return;
        }
        if (on) on(e);
        depth++;
        inner(e);
        depth--;
    }
    // The queries under an expression: their expressions are roots of their own.
    void inner(ExprRef e)
    {
        if (e.query()) {   // an L2 one's AST made (B3d3: the parse's subqueries are L2 items)
            kept.push_back(query_ast(e.query(), nullptr));
            query(*kept.back());
        }
        for (ExprRef a: e.args()) {
            if (a) inner(a);
        }
        if (e.else_()) inner(e.else_());
        if (e.filter()) inner(e.filter());
    }
    std::vector<ast::QueryP> kept;   // the ASTs made of L2 queries, the roots' nodes'
    void exprs(const auto& xs)
    {
        for (size_t i = 0; i < xs.size(); i++) expr(xs[i]);
    }
    void items(const std::vector<ast::SelectItem>& xs)
    {
        for (const auto& i: xs) expr(i.expr);
    }
    void order(const std::vector<ast::OrderItem>& xs)
    {
        for (const auto& o: xs) expr(o.expr);
    }
    void table(const ast::TableRef& t)
    {
        if (t.query) query(*t.query);
        if (t.left) table(*t.left);
        if (t.right) table(*t.right);
        expr(t.on);
        exprs(t.args);
    }
    void query(const ast::Query& q)
    {
        if (on_query && depth == 0) on_query(QueryRef(q));
        const bool top = depth == 0;
        depth++;
        struct Out {
            int& d;
            ~Out() { d--; }
        } out{depth};
        if (q.left) query(*q.left);
        if (q.right) query(*q.right);
        for (const auto& r: q.values) exprs(r);
        exprs(q.distinct_on);
        items(q.items);
        for (const auto& t: q.from) {
            if (t) table(*t);
        }
        expr(q.where);
        exprs(q.group);
        expr(q.having);
        order(q.order);
        expr(q.limit);
        expr(q.offset);
        for (const auto& c: q.with) {
            if (c.query) query(*c.query);
            if (c.dml && top) stmt(*c.dml);   // B2c4c: a nested one's statement is L2's mark (B4's)
        }
    }
    void stmt(const ast::Stmt& s)
    {
        if (s.query) query(*s.query.ast());
        expr(s.call);
        for (const auto& c: s.columns) {
            expr(c.default_);
            expr(c.generated);
        }
        for (const auto& c: s.checks) expr(c.expr);
        exprs(s.index_exprs);
        // An assignment's subscripts (SET a[i] = ...) are the statement's target, B4's
        // item: their bounds are expressions.
        for (const auto& r: s.col_subs) {
            for (const auto& x: r) {
                if (x) exprs(x->args());
            }
        }
        for (const auto& [n, x]: s.sets) expr(x);
        expr(s.using_expr);
        for (const auto& t: s.from) {
            if (t) table(*t);
        }
        expr(s.where);
        items(s.returning);
        exprs(s.args);
        expr(s.default_);
        for (const auto& c: s.with) {
            if (c.query) query(*c.query);
            if (c.dml) stmt(*c.dml);
        }
        for (const auto& m: s.more) {
            if (m) stmt(*m);
        }
    }
};

// ---- an expression against another, field by field (Expr::src aside: a stored
// expression's text, L1's)

struct Diff {
    std::string where;

    bool fail(std::string what)
    {
        if (where.empty()) where = std::move(what);
        return false;
    }
    bool type(const ast::TypeName& a, const ast::TypeName& b, const char* w)
    {
        if (a.name != b.name || a.m1 != b.m1 || a.m2 != b.m2 || a.collation != b.collation) return fail(std::format("{}: the type", w));
        if (a.pos != b.pos || a.coll_pos != b.coll_pos) return fail(std::format("{}: the type's positions", w));
        return true;
    }
    bool format(const ast::JsonFormat& a, const ast::JsonFormat& b)
    {
        if (a.json != b.json || a.encoding != b.encoding || a.pos != b.pos || a.enc_pos != b.enc_pos) return fail("a JSON format");
        return true;
    }
    bool behavior(const ast::JsonClause::Behavior& a, const ast::JsonClause::Behavior& b)
    {
        if (a.kind != b.kind || a.def != b.def || a.pos != b.pos) return fail("a JSON behavior");
        return true;
    }
    // B3d4: JSON_TABLE's parts.
    bool jcols(const std::vector<ast::JsonTableCol>& a, const std::vector<ast::JsonTableCol>& b)
    {
        if (a.size() != b.size()) return fail("JSON_TABLE: the columns' number");
        for (size_t i = 0; i < a.size(); i++) {
            const auto &x = a[i], &y = b[i];
            if (x.kind != y.kind || x.name != y.name || x.pos != y.pos || x.path != y.path || x.path_pos != y.path_pos) {
                return fail("JSON_TABLE: a column");
            }
            if (!expr(x.fn.ast().get(), y.fn.ast().get()) || !jcols(x.cols, y.cols)) return false;
        }
        return true;
    }
    bool jtable(const ast::JsonTable* a, const ast::JsonTable* b)
    {
        if (!a || !b) return a == b || fail("JSON_TABLE on one side");
        if (a->path_name != b->path_name || a->name_pos != b->name_pos || a->names != b->names) return fail("JSON_TABLE: its path's name or PASSING's");
        if (!format(a->format, b->format) || !behavior(a->on_error, b->on_error)) return false;
        if (a->formats.size() != b->formats.size() || a->passing.size() != b->passing.size()) return fail("JSON_TABLE: PASSING");
        for (size_t i = 0; i < a->formats.size(); i++) {
            if (!format(a->formats[i], b->formats[i])) return false;
        }
        for (size_t i = 0; i < a->passing.size(); i++) {
            if (!expr(a->passing[i].ast().get(), b->passing[i].ast().get())) return false;
        }
        return expr(a->context.ast().get(), b->context.ast().get()) && expr(a->path.ast().get(), b->path.ast().get()) && jcols(a->cols, b->cols);
    }
    bool json(const ast::JsonClause* a, const ast::JsonClause* b)
    {
        if (!a || !b) return a == b || fail("the JSON clauses");
        if (a->form != b->form || a->absent != b->absent || a->unique != b->unique || a->returning != b->returning ||
            a->names != b->names || a->wrapper != b->wrapper || a->quotes != b->quotes || a->column != b->column) {
            return fail("the JSON clauses");
        }
        if (a->formats.size() != b->formats.size()) return fail("the JSON formats' number");
        for (size_t i = 0; i < a->formats.size(); i++) {
            if (!format(a->formats[i], b->formats[i])) return false;
        }
        if (a->ret_pos != b->ret_pos) return fail("RETURNING's position");
        return format(a->format, b->format) && format(a->ret_format, b->ret_format) && type(a->ret, b->ret, "RETURNING") &&
               behavior(a->on_empty, b->on_empty) && behavior(a->on_error, b->on_error);
    }
    bool order(const std::vector<ast::OrderItem>& a, const std::vector<ast::OrderItem>& b)
    {
        if (a.size() != b.size()) return fail("an ORDER BY's length");
        for (size_t i = 0; i < a.size(); i++) {
            if (a[i].desc != b[i].desc || a[i].nulls != b[i].nulls) return fail("a sort key");
            if (!expr(a[i].expr.ast().get(), b[i].expr.ast().get())) return false;
        }
        return true;
    }
    bool bound(const ast::FrameBound& a, const ast::FrameBound& b)
    {
        if (a.kind != b.kind || a.pos != b.pos) return fail("a frame bound");
        return expr(a.n.ast().get(), b.n.ast().get());
    }
    bool window(const ast::WindowDef* a, const ast::WindowDef* b)
    {
        if (!a || !b) return a == b || fail("OVER");
        if (a->mode != b->mode || a->exclude != b->exclude || a->between != b->between || a->ref != b->ref || a->bare != b->bare) {
            return fail("a window");
        }
        if (a->pos != b->pos) return fail("a window's position");
        if (a->partition.size() != b->partition.size()) return fail("PARTITION BY's length");
        for (size_t i = 0; i < a->partition.size(); i++) {
            if (!expr(a->partition[i].ast().get(), b->partition[i].ast().get())) return false;
        }
        if (!order(a->order, b->order)) return false;
        if (a->mode == ast::FrameMode::none) return true;
        return bound(a->start, b->start) && bound(a->end, b->end);
    }
    bool names(const std::vector<std::string>& a, const std::vector<std::string>& b, std::string_view what)
    {
        return a == b || fail(std::format("{}: names", what));
    }
    bool exprs(const std::vector<ExprH>& a, const std::vector<ExprH>& b, std::string_view what)
    {
        if (a.size() != b.size()) return fail(std::format("{}: {} expressions read as {}", what, a.size(), b.size()));
        for (size_t i = 0; i < a.size(); i++) {
            if (!expr(a[i].ast().get(), b[i].ast().get())) return false;
        }
        return true;
    }
    bool table(const ast::TableRef* a, const ast::TableRef* b)
    {
        if (!a || !b) return a == b || fail("a range present on one side");
        const std::string k = std::format("range {} \"{}\"", int(a->kind), a->name);
        if (a->kind != b->kind) return fail(std::format("{}: read as kind {}", k, int(b->kind)));
        if (a->pos != b->pos || a->name_end != b->name_end || a->col_defs_pos != b->col_defs_pos) return fail(std::format("{}: a place", k));
        if (a->schema != b->schema || a->name != b->name || a->alias != b->alias) return fail(std::format("{}: schema, name or alias", k));
        if (!names(a->col_aliases, b->col_aliases, k) || !names(a->using_cols, b->using_cols, k) || !names(a->arg_names, b->arg_names, k)) return false;
        if (a->join != b->join || a->natural != b->natural || a->lateral != b->lateral || a->ordinality != b->ordinality || a->only != b->only ||
            a->variadic != b->variadic || a->has_col_defs != b->has_col_defs) {
            return fail(std::format("{}: a flag", k));
        }
        if (!a->arg_names.empty() && a->arg_name_pos != b->arg_name_pos) return fail(std::format("{}: arg_name_pos", k));
        if (a->col_defs.size() != b->col_defs.size()) return fail(std::format("{}: the column definitions' number", k));
        for (size_t i = 0; i < a->col_defs.size(); i++) {
            if (a->col_defs[i].name != b->col_defs[i].name) return fail(std::format("{}: a column definition's name", k));
            if (!type(a->col_defs[i].type, b->col_defs[i].type, "a column definition")) return false;
        }
        if (!jtable(a->jtable.get(), b->jtable.get())) return false;
        return exprs(a->args, b->args, k) && expr(a->on.ast().get(), b->on.ast().get()) && query(a->query.get(), b->query.get()) &&
               table(a->left.get(), b->left.get()) && table(a->right.get(), b->right.get());
    }
    bool query(const ast::Query* a, const ast::Query* b)
    {
        if (!a || !b) return a == b || fail("a query present on one side");
        if (a->pos != b->pos) return fail(std::format("a query: pos {} read as {}", a->pos, b->pos));
        if (a->op != b->op || a->all != b->all || a->is_values != b->is_values || a->distinct != b->distinct || a->with_ties != b->with_ties ||
            a->recursive != b->recursive || a->locking != b->locking) {
            return fail("a query: a flag");
        }
        if (a->values.size() != b->values.size()) return fail("VALUES: its rows' number");
        for (size_t i = 0; i < a->values.size(); i++) {
            if (!exprs(a->values[i], b->values[i], "a VALUES row")) return false;
        }
        if (a->items.size() != b->items.size()) return fail(std::format("a query: {} targets read as {}", a->items.size(), b->items.size()));
        for (size_t i = 0; i < a->items.size(); i++) {
            const auto& x = a->items[i];
            const auto& y = b->items[i];
            if (x.alias != y.alias || x.star != y.star || x.star_qual != y.star_qual || x.pos != y.pos) return fail("a target: alias, star or place");
            if (!expr(x.expr.ast().get(), y.expr.ast().get())) return false;
        }
        if (a->from.size() != b->from.size()) return fail("FROM's length");
        for (size_t i = 0; i < a->from.size(); i++) {
            if (!table(a->from[i].get(), b->from[i].get())) return false;
        }
        if (a->grouping_sets != b->grouping_sets) return fail("the grouping sets");
        if (a->windows.size() != b->windows.size()) return fail("WINDOW's length");
        for (size_t i = 0; i < a->windows.size(); i++) {
            if (a->windows[i].first != b->windows[i].first) return fail("a WINDOW's name");
            if (!window(a->windows[i].second.get(), b->windows[i].second.get())) return false;
        }
        if (a->with.size() != b->with.size()) return fail("WITH's length");
        for (size_t i = 0; i < a->with.size(); i++) {
            const auto& x = a->with[i];
            const auto& y = b->with[i];
            const bool xm = x.dml || x.modifies, ym = y.dml || y.modifies;
            if (x.name != y.name || x.pos != y.pos || xm != ym) return fail("a WITH query's name or place");
            if (!names(x.cols, y.cols, "a WITH query")) return false;
            if (xm) continue;   // B2c4c: a nested data-modifying one, L2's mark (its statement B4's)
            if (!query(x.query.get(), y.query.get())) return false;
        }
        return query(a->left.get(), b->left.get()) && query(a->right.get(), b->right.get()) && exprs(a->distinct_on, b->distinct_on, "DISTINCT ON") &&
               expr(a->where.ast().get(), b->where.ast().get()) && exprs(a->group, b->group, "GROUP BY") && expr(a->having.ast().get(), b->having.ast().get()) &&
               order(a->order, b->order) && expr(a->limit.ast().get(), b->limit.ast().get()) && expr(a->offset.ast().get(), b->offset.ast().get());
    }
    bool expr(const ast::Expr* a, const ast::Expr* b)
    {
        if (!a || !b) return a == b || fail("an operand present on one side");
        const std::string k = std::format("kind {}", int(a->kind));
        if (a->kind != b->kind) return fail(std::format("{}: read as kind {}", k, int(b->kind)));
        if (a->pos != b->pos) return fail(std::format("{}: pos {} read as {}", k, a->pos, b->pos));
        if (a->op_pos != b->op_pos) return fail(std::format("{}: op_pos", k));
        if (a->parens != b->parens) return fail(std::format("{}: parens", k));
        if (a->kind == EK::literal && a->lit != b->lit) return fail(std::format("{}: lit", k));
        if (a->text != b->text || a->qual != b->qual || a->op != b->op) return fail(std::format("{}: text, qual or op", k));
        if (a->param != b->param || a->distinct != b->distinct || a->star != b->star || a->negated != b->negated ||
            a->symmetric != b->symmetric || a->sql_syntax != b->sql_syntax || a->within_group != b->within_group || a->variadic != b->variadic) {
            return fail(std::format("{}: a flag", k));
        }
        if (a->arg_names != b->arg_names) return fail(std::format("{}: arg_names", k));
        if (!a->arg_names.empty() && a->arg_name_pos != b->arg_name_pos) return fail(std::format("{}: arg_name_pos", k));
        if (a->kind == EK::cast && !type(a->type, b->type, "a cast")) return false;
        if (a->args.size() != b->args.size()) return fail(std::format("{}: {} operands read as {}", k, a->args.size(), b->args.size()));
        for (size_t i = 0; i < a->args.size(); i++) {
            if (!expr(a->args[i].ast().get(), b->args[i].ast().get())) return false;
        }
        return expr(a->else_.ast().get(), b->else_.ast().get()) && expr(a->filter.ast().get(), b->filter.ast().get()) && window(a->over.get(), b->over.get()) &&
               order(a->agg_order, b->agg_order) && json(a->json.get(), b->json.get()) && query(a->query.get(), b->query.get());
    }
};

}   // namespace

TEST_CASE("sql l2: B1, every expression of the regression inputs reads back from L2 as itself", "[sql][l2]")
{
    AstParse ast_parse;
    size_t files = 0, exprs = 0, round = 0;
    std::map<std::string, size_t> skipped;      // not held (a subquery): how often
    std::map<std::string, std::string> broken;  // the difference: the first statement of it
    for (const auto& f: std::filesystem::directory_iterator(MEMORIA_PGDIFF_INPUTS)) {
        if (f.path().extension() != ".sql") continue;
        files++;
        std::ifstream in(f.path());
        std::stringstream ss;
        ss << in.rdbuf();
        for (const auto& st: sql_corpus::statements(ss.str())) {
            auto parsed = parse_sql(st);
            if (!parsed) continue;
            Roots roots;
            roots.on = [&](ExprRef e) {
                exprs++;
                auto t = l3::l2_of(e);
                if (!t) {
                    if (sqlstate(t.error()) == "0A000") {
                        skipped[sql_message(t.error())]++;
                        return;
                    }
                    broken.try_emplace(std::format("written (kind {}, {}): {}", int(e.kind()), e.op(), sql_message(t.error())), f.path().filename().string() + ": " + st);
                    return;
                }
                auto back = l3::l2_to_ast(t->root());
                if (!back) {
                    broken.try_emplace("read: " + sql_message(back.error()), f.path().filename().string() + ": " + st);
                    return;
                }
                Diff d;
                if (!d.expr(&e.ast(), back->ast().get())) {
                    broken.try_emplace(std::format("{} (a root of kind {}, {})", d.where, int(e.kind()), e.op()), f.path().filename().string() + ": " + st);
                    return;
                }
                round++;
            };
            for (const auto& s: *parsed) {
                if (s) roots.stmt(*s);
            }
        }
    }
    std::string skips;
    for (const auto& [what, n]: skipped) skips += std::format("\n  {} x {}", n, what);
    for (const auto& [what, where]: broken) UNSCOPED_INFO(what << "\n    " << where.substr(0, 400));
    CHECK(broken.empty());
    CHECK(files > 100);
    CHECK(round > 10000);
    WARN(std::format("sql l2 B1: {} files, {} expressions, {} read back as themselves; not held:{}", files, exprs, round, skips));
}

// B3b: every query of the regression inputs, written as L2 (l3::l2_of) and read back
// (l3::l2_query_ast), is itself: its names, targets and ranges as written, its places.
// B3d1: so is query_ast of its reading as an L2 item.
TEST_CASE("sql l2: B3b, every query of the regression inputs reads back from L2 as itself", "[sql][l2]")
{
    AstParse ast_parse;
    size_t queries = 0, round = 0;
    std::map<std::string, size_t> skipped;
    std::map<std::string, std::string> broken;
    for (const auto& f: std::filesystem::directory_iterator(MEMORIA_PGDIFF_INPUTS)) {
        if (f.path().extension() != ".sql") continue;
        std::ifstream in(f.path());
        std::stringstream ss;
        ss << in.rdbuf();
        for (const auto& st: sql_corpus::statements(ss.str())) {
            auto parsed = parse_sql(st);
            if (!parsed) continue;
            Roots roots;
            roots.on_query = [&](QueryRef q) {
                queries++;
                auto doc = l3::l2_of(q);
                if (!doc) {
                    if (sqlstate(doc.error()) == "0A000") {
                        skipped[sql_message(doc.error())]++;
                        return;
                    }
                    broken.try_emplace("written: " + sql_message(doc.error()), f.path().filename().string() + ": " + st);
                    return;
                }
                auto back = l3::l2_query_ast(*doc);
                if (!back) {
                    broken.try_emplace("read: " + sql_message(back.error()), f.path().filename().string() + ": " + st);
                    return;
                }
                Diff d;
                if (!d.query(&q.ast(), back->get())) {
                    broken.try_emplace(d.where, f.path().filename().string() + ": " + st);
                    return;
                }
                // B3d1: the AST query_ast makes of the L2 reading is the query too.
                auto n = ir::l3::Query::view(doc->root_object());
                REQUIRE(n);
                const ast::QueryP via = query_ast(QueryRef::of_l2(n->idl_map_.borrow()));
                Diff dv;
                if (!dv.query(&q.ast(), via.get())) {
                    broken.try_emplace("query_ast: " + dv.where, f.path().filename().string() + ": " + st);
                    return;
                }
                round++;
            };
            for (const auto& s: *parsed) {
                if (s) roots.stmt(*s);
            }
        }
    }
    std::string skips;
    for (const auto& [what, n]: skipped) skips += std::format("\n  {} x {}", n, what);
    for (const auto& [what, where]: broken) UNSCOPED_INFO(what << "\n    " << where.substr(0, 400));
    CHECK(broken.empty());
    CHECK(round > 5000);
    WARN(std::format("sql l2 B3b: {} queries, {} read back as themselves; not held:{}", queries, round, skips));
}

// The forms L2 holds and L3 does not: a column by its name, x.*, a parameter by number,
// DEFAULT, positions and parentheses.
TEST_CASE("sql l2: B1, L2's own forms", "[sql][l2]")
{
    AstParse ast_parse;
    auto parsed = parse_sql("UPDATE t SET a = DEFAULT, b = (s.t.c + $2) * (r).* WHERE x.* IS NOT NULL");
    REQUIRE(parsed);
    REQUIRE(parsed->size() == 1);
    const ast::Stmt& s = *(*parsed)[0];
    size_t n = 0;
    Roots roots;
    roots.on = [&](ExprRef r) {
        const ast::Expr& e = r.ast();
        n++;
        auto t = l3::l2_of(e);
        REQUIRE(t);
        auto back = l3::l2_to_ast(t->root());
        REQUIRE(back);
        Diff d;
        INFO(d.where);
        CHECK(d.expr(&e, back->ast().get()));
        CHECK((*back)->pos() == e.pos);
    };
    roots.stmt(s);
    CHECK(n == 3);
    // DEFAULT an item of its own; a column by its name, not by attnum.
    auto t = l3::l2_of(*s.sets[0].second);
    REQUIRE(t);
    const l3::ir::Expr d = t->root();
    CHECK(d.get_if<l3::ir::DefaultExpr>());
    REQUIRE(s.where);
    auto w = l3::l2_of(*s.where);
    REQUIRE(w);
    const l3::ir::Expr root = w->root();
    auto is = root.get_if<l3::ir::Is>();
    REQUIRE(is);
    const l3::ir::Expr arg = is->arg();
    auto c = arg.get_if<l3::ir::ColName>();
    REQUIRE(c);
    CHECK(c->name() == "x");
    CHECK(c->star());
}

// B2a (docs/sql-binder-writ-design.md): an ExprRef is the binder's reading of an
// expression; its address is refused (the binder's maps key by id(), the expression's
// identity, not by the handle's place: "an ExprRef's identity is id(), not its address").
template <typename T>
concept addressable = requires(const T r) { &r; };

TEST_CASE("sql l2: B2a, ExprRef's identity", "[sql][l2]")
{
    AstParse ast_parse;
    static_assert(!addressable<ExprRef>);
    static_assert(addressable<const ast::Expr*>);
    auto parsed = parse_sql("SELECT a + 1");
    REQUIRE(parsed);
    const ast::Expr& e = (*parsed)[0]->query.ast()->items[0].expr->ast();
    const ExprRef r = e, r2 = e;
    CHECK(r.id() == &e);
    CHECK(r == r2);
    CHECK(r.args()[0].text() == "a");
    CHECK(r.args()[1].id() == e.args[1].ast().get());
    size_t n = 0;
    for (ExprRef a: r.args()) n += a ? 1 : 0;
    CHECK(n == 2);
    CHECK_FALSE(ExprRef{});
}

// B2b: what the binder makes. A call made again keeps its DISTINCT, clauses and position
// and drops names; its operands are the statement's own nodes.
TEST_CASE("sql l2: B2b, the binder's expressions", "[sql][l2]")
{
    AstParse ast_parse;
    auto parsed = parse_sql("SELECT count(DISTINCT a) FILTER (WHERE b) FROM t");
    REQUIRE(parsed);
    const ExprRef e = (*parsed)[0]->query->items()[0].expr();
    ExprBuilder made;
    const ExprRef a = ExprRef(e).args()[0];
    const ExprRef c = made.with_call(e, "count", std::array{a});
    CHECK(c.op() == "count");
    CHECK(c.distinct());
    CHECK(c.filter() == ExprRef(e).filter());
    CHECK(c.pos() == e.pos());
    CHECK(c.arg_names().empty());
    CHECK(c.args()[0] == a);
    const ExprRef b = made.binary("=", a, made.literal(ast::Lit::integer, "1", 7), 5);
    CHECK(b.kind() == ast::EK::binary);
    CHECK(b.args()[0] == a);
    CHECK(b.args()[1].text() == "1");
    CHECK(b.pos() == 5);
    // held: the AST's containers hold it, owning nothing.
    CHECK(ExprBuilder::held(a).ast().use_count() == 0);
    CHECK(ExprBuilder::held(a).ast().get() == a.id());
}

// B2c2a: ExprRef's two halves read alike. Every expression of the regression inputs that
// L2 holds as ExprRef reads it (no query, window, ORDER BY of an aggregate, SQL/JSON
// clause: B3's), written as L2 (l3::l2_of) and read as an L2 node, gives what its AST
// gives, accessor by accessor, its operands' too.
namespace {

// What an L2 node read by ExprRef holds.
bool plain(ExprRef e)
{
    if (!e) return true;
    if (e.query() || e.over() || e.json() || !e.agg_order().empty() || e.kind() == EK::json_ctor || e.kind() == EK::is_json) return false;
    for (ExprRef a: e.args()) {
        if (!plain(a)) return false;
    }
    return plain(e.else_()) && plain(e.filter());
}

struct Alike {
    std::string where;
    bool l2_only = true;   // B2c2a: every node of b an L2 node; B2c2c: either, counted
    size_t l2_nodes = 0, nodes = 0;

    bool fail(std::string what)
    {
        if (where.empty()) where = std::move(what);
        return false;
    }
    bool expr(ExprRef a, ExprRef b)
    {
        if (bool(a) != bool(b)) return fail("an operand's presence");
        if (!a) return true;
        nodes++;
        if (b.is_l2()) l2_nodes++;
        else if (l2_only) return fail("not an L2 node");
        const std::string k = std::format("kind {}", int(a.kind()));
        if (a.kind() != b.kind()) return fail(std::format("{} read as kind {}", k, int(b.kind())));
        if (a.pos() != b.pos() || a.op_pos() != b.op_pos()) return fail(k + ": a position");
        if (a.lit() != b.lit() || a.text() != b.text() || a.qual() != b.qual() || a.op() != b.op() || a.param() != b.param()) {
            return fail(std::format("{}: its names ({} {} {} / {} {} {})", k, a.text(), a.qual(), a.op(), b.text(), b.qual(), b.op()));
        }
        if (a.distinct() != b.distinct() || a.star() != b.star() || a.negated() != b.negated() || a.symmetric() != b.symmetric() ||
            a.parens() != b.parens() || a.sql_syntax() != b.sql_syntax() || a.within_group() != b.within_group() ||
            a.variadic() != b.variadic()) {
            return fail(k + ": a flag");
        }
        if (a.arg_names() != b.arg_names() || a.arg_name_pos() != b.arg_name_pos()) return fail(k + ": the arguments' names");
        if (a.kind() == EK::cast) {
            const auto x = a.type(), y = b.type();
            if (x.name != y.name || x.m1 != y.m1 || x.m2 != y.m2 || x.collation != y.collation || x.pos != y.pos || x.coll_pos != y.coll_pos) {
                return fail(k + ": the type");
            }
        }
        const auto xs = a.args(), ys = b.args();
        if (xs.size() != ys.size()) return fail(std::format("{}: {} operands read as {}", k, xs.size(), ys.size()));
        size_t i = 0;
        for (ExprRef y: ys) {
            if (!expr(xs[i++], y)) return false;
        }
        return expr(a.else_(), b.else_()) && expr(a.filter(), b.filter()) && query(a.query(), b.query()) && window(a.over(), b.over()) &&
               sorts(a.agg_order(), b.agg_order(), k + ": its ORDER BY");
    }

    // B3c: the readings of a query's parts alike.
    bool names(NameRefs a, NameRefs b, std::string_view what) { return a.strings() == b.strings() || fail(std::format("{}: names", what)); }
    bool exprs(Exprs a, Exprs b, std::string_view what)
    {
        if (a.size() != b.size()) return fail(std::format("{}: {} expressions read as {}", what, a.size(), b.size()));
        for (size_t i = 0; i < a.size(); i++) {
            if (!expr(a[i], b[i])) return false;
        }
        return true;
    }
    bool sorts(Sorts a, Sorts b, std::string_view what)
    {
        if (a.size() != b.size()) return fail(std::format("{}: {} sort keys read as {}", what, a.size(), b.size()));
        for (size_t i = 0; i < a.size(); i++) {
            if (a[i].desc() != b[i].desc() || a[i].nulls() != b[i].nulls()) return fail(std::format("{}: a sort key", what));
            if (!expr(a[i].expr(), b[i].expr())) return false;
        }
        return true;
    }
    bool window(WindowRef a, WindowRef b)
    {
        if (bool(a) != bool(b)) return fail("a window's presence");
        if (!a) return true;
        if (a.name() != b.name() || a.ref() != b.ref() || a.mode() != b.mode() || a.exclude() != b.exclude() || a.between() != b.between() ||
            a.bare() != b.bare() || a.pos() != b.pos()) {
            return fail("a window");
        }
        const auto sa = a.start(), sb = b.start(), ea = a.end(), eb = b.end();
        if (sa.kind != sb.kind || sa.pos != sb.pos || ea.kind != eb.kind || ea.pos != eb.pos) return fail("a window's frame");
        return exprs(a.partition(), b.partition(), "PARTITION BY") && sorts(a.order(), b.order(), "a window's ORDER BY") && expr(sa.n, sb.n) &&
               expr(ea.n, eb.n);
    }
    bool range(RangeRef a, RangeRef b)
    {
        if (bool(a) != bool(b)) return fail("a range's presence");
        if (!a) return true;
        const std::string k = std::format("range {} \"{}\"", int(a.kind()), a.name());
        if (a.kind() != b.kind()) return fail(std::format("{}: read as kind {}", k, int(b.kind())));
        if (a.pos() != b.pos() || a.name_end() != b.name_end() || a.col_defs_pos() != b.col_defs_pos()) return fail(k + ": a place");
        if (a.schema() != b.schema() || a.name() != b.name() || a.alias() != b.alias()) return fail(k + ": schema, name or alias");
        if (a.join() != b.join() || a.natural() != b.natural() || a.lateral() != b.lateral() || a.ordinality() != b.ordinality() ||
            a.only() != b.only() || a.variadic() != b.variadic() || a.has_col_defs() != b.has_col_defs()) {
            return fail(k + ": a flag");
        }
        if (a.arg_name_pos() != b.arg_name_pos()) return fail(k + ": arg_name_pos");
        const auto da = a.col_defs(), db = b.col_defs();
        if (da.size() != db.size()) return fail(k + ": the column definitions' number");
        for (size_t i = 0; i < da.size(); i++) {
            const auto &x = da[i].type, &y = db[i].type;
            if (da[i].name != db[i].name || x.name != y.name || x.m1 != y.m1 || x.m2 != y.m2 || x.pos != y.pos) return fail(k + ": a column definition");
        }
        return names(a.col_aliases(), b.col_aliases(), k) && names(a.using_cols(), b.using_cols(), k) && names(a.arg_names(), b.arg_names(), k) &&
               exprs(a.args(), b.args(), k) && expr(a.on(), b.on()) && query(a.query(), b.query()) && range(a.left(), b.left()) &&
               range(a.right(), b.right());
    }
    bool query(QueryRef a, QueryRef b)
    {
        if (bool(a) != bool(b)) return fail("a query's presence");
        if (!a) return true;
        if (a.pos() != b.pos()) return fail(std::format("a query: pos {} read as {}", a.pos(), b.pos()));
        if (a.op() != b.op() || a.all() != b.all() || a.is_values() != b.is_values() || a.distinct() != b.distinct() ||
            a.with_ties() != b.with_ties() || a.recursive() != b.recursive() || a.locking() != b.locking() || a.has_grouping_sets() != b.has_grouping_sets()) {
            return fail("a query: a flag");
        }
        const ExprRows va = a.values(), vb = b.values();
        if (va.size() != vb.size()) return fail("VALUES: its rows' number");
        for (size_t i = 0; i < va.size(); i++) {
            if (!exprs(va[i], vb[i], "a VALUES row")) return false;
        }
        const auto ia = a.items(), ib = b.items();
        if (ia.size() != ib.size()) return fail(std::format("a query: {} targets read as {}", ia.size(), ib.size()));
        for (size_t i = 0; i < ia.size(); i++) {
            if (ia[i].alias() != ib[i].alias() || ia[i].star() != ib[i].star() || ia[i].star_qual() != ib[i].star_qual() || ia[i].pos() != ib[i].pos()) {
                return fail("a target: alias, star or place");
            }
            if (!expr(ia[i].expr(), ib[i].expr())) return false;
        }
        const Ranges fa = a.from(), fb = b.from();
        if (fa.size() != fb.size()) return fail("FROM's length");
        for (size_t i = 0; i < fa.size(); i++) {
            if (!range(fa[i], fb[i])) return false;
        }
        if (a.grouping_sets() != b.grouping_sets()) return fail("the grouping sets");
        const Windows wa = a.windows(), wb = b.windows();
        if (wa.size() != wb.size()) return fail("WINDOW's length");
        for (size_t i = 0; i < wa.size(); i++) {
            if (!window(wa[i], wb[i])) return false;
        }
        const auto ca = a.with(), cb = b.with();
        if (ca.size() != cb.size()) return fail("WITH's length");
        for (size_t i = 0; i < ca.size(); i++) {
            if (ca[i].name() != cb[i].name() || ca[i].pos() != cb[i].pos() || ca[i].modifies() != cb[i].modifies()) return fail("a WITH query");
            if (!names(ca[i].cols(), cb[i].cols(), "a WITH query")) return false;
            if (ca[i].modifies()) continue;   // B2c4c: a nested one, L2's mark
            if (!query(ca[i].query(), cb[i].query())) return false;
        }
        return query(a.left(), b.left()) && query(a.right(), b.right()) && exprs(a.distinct_on(), b.distinct_on(), "DISTINCT ON") &&
               expr(a.where(), b.where()) && exprs(a.group(), b.group(), "GROUP BY") && expr(a.having(), b.having()) &&
               sorts(a.order(), b.order(), "ORDER BY") && expr(a.limit(), b.limit()) && expr(a.offset(), b.offset());
    }
};

}   // namespace

TEST_CASE("sql l2: B2c2a, ExprRef reads an L2 node as its AST", "[sql][l2]")
{
    AstParse ast_parse;
    static_assert(l2::code::Lit == ir::l3::Lit::idl_code && l2::code::Unary == ir::l3::Unary::idl_code &&
                  l2::code::Binary == ir::l3::Binary::idl_code && l2::code::Func == ir::l3::Func::idl_code &&
                  l2::code::Case == ir::l3::Case::idl_code && l2::code::Cast == ir::l3::Cast::idl_code &&
                  l2::code::Is == ir::l3::Is::idl_code && l2::code::Between == ir::l3::Between::idl_code &&
                  l2::code::InList == ir::l3::InList::idl_code && l2::code::Like == ir::l3::Like::idl_code &&
                  l2::code::Row == ir::l3::Row::idl_code && l2::code::Array == ir::l3::Array::idl_code &&
                  l2::code::Subscript == ir::l3::Subscript::idl_code && l2::code::AnyArray == ir::l3::AnyArray::idl_code &&
                  l2::code::Field == ir::l3::Field::idl_code && l2::code::Collate == ir::l3::Collate::idl_code &&
                  l2::code::Json == ir::l3::Json::idl_code && l2::code::SubLink == ir::l3::SubLink::idl_code &&
                  l2::code::ColName == ir::l3::ColName::idl_code && l2::code::ParamRef == ir::l3::ParamRef::idl_code &&
                  l2::code::DefaultExpr == ir::l3::DefaultExpr::idl_code,
                  "ExprRef's L2 codes are lib/ir/l3.logos's");
    size_t exprs = 0, alike = 0, not_plain = 0;
    std::map<std::string, std::string> broken;
    for (const auto& f: std::filesystem::directory_iterator(MEMORIA_PGDIFF_INPUTS)) {
        if (f.path().extension() != ".sql") continue;
        std::ifstream in(f.path());
        std::stringstream ss;
        ss << in.rdbuf();
        for (const auto& st: sql_corpus::statements(ss.str())) {
            auto parsed = parse_sql(st);
            if (!parsed) continue;
            Roots roots;
            roots.on = [&](ExprRef e) {
                exprs++;
                if (!plain(e)) not_plain++;   // B3f1: read alike too (a query, a window, SQL/JSON)
                auto t = l3::l2_of(e);
                if (!t) return;   // B1's law counts these
                const ir::l3::Expr root = t->root();
                Alike d;
                if (!d.expr(e, ExprRef::of_l2(root.idl_map().borrow()))) {
                    broken.try_emplace(d.where, f.path().filename().string() + ": " + st);
                    return;
                }
                alike++;
            };
            for (const auto& s: *parsed) {
                if (s) roots.stmt(*s);
            }
        }
    }
    for (const auto& [what, where]: broken) UNSCOPED_INFO(what << "\n    " << where.substr(0, 400));
    CHECK(broken.empty());
    CHECK(alike > 10000);
    WARN(std::format("sql l2 B2c2a: {} expressions, {} read alike, {} of them with a query, a window or SQL/JSON clauses", exprs, alike,
                     not_plain));
}

// B3b: the forms L2 holds for a query: a relation by its name (schema, ONLY, alias,
// column aliases), a target as written (`q.*`, an alias, `*`), a function in FROM by its
// name, places; the law's comparison sees a place moved.
TEST_CASE("sql l2: B3b, L2's query forms", "[sql][l2]")
{
    AstParse ast_parse;
    const std::string_view sql =
        "SELECT u.*, a AS x, * FROM ONLY s.t AS u (c) JOIN s.f(1) WITH ORDINALITY AS g ON true "
        "WHERE EXISTS (SELECT 1)";
    auto parsed = parse_sql(sql);
    REQUIRE(parsed);
    REQUIRE(parsed->size() == 1);
    const ast::Query& q = *(*parsed)[0]->query.ast();
    auto doc = l3::l2_of(QueryRef(q));
    REQUIRE(doc);
    auto n = l3::ir::Query::view(doc->root_object());
    REQUIRE(n);
    CHECK(!n->targets());
    auto items = n->items();
    REQUIRE(items);
    REQUIRE(items->size() == 3);
    CHECK((*items)[0].star());
    CHECK((*items)[0].star_qual() == "u");
    CHECK((*items)[0].pos() == sql.find("u.*"));
    CHECK((*items)[1].alias() == "x");
    CHECK((*items)[2].star());
    CHECK(!(*items)[2].star_qual());
    CHECK(!n->pos());   // the statement's first byte: none written
    auto rs = n->ranges();
    REQUIRE(rs);
    REQUIRE(rs->size() == 1);
    const l3::ir::Range r0 = (*rs)[0];
    auto j = r0.get_if<l3::ir::JoinRange>();
    REQUIRE(j);
    const l3::ir::Range lhs = j->lhs();
    auto rel = lhs.get_if<l3::ir::RelName>();
    REQUIRE(rel);
    CHECK(rel->schema_name() == "s");
    CHECK(rel->name() == "t");
    CHECK(rel->only());
    CHECK(rel->alias() == "u");
    REQUIRE(rel->col_aliases());
    CHECK((*rel->col_aliases())[0].text() == "c");
    const l3::ir::Range rhs = j->rhs();
    auto fn = rhs.get_if<l3::ir::FuncRange>();
    REQUIRE(fn);
    CHECK(fn->schema_name() == "s");
    CHECK(fn->call().name() == "f");
    CHECK(fn->ordinality());
    CHECK(fn->cols().size() == 0);
    // The subquery under WHERE an L2 query too, its place kept.
    const l3::ir::Expr cond = *n->cond();
    auto ex = cond.get_if<l3::ir::SubLink>();
    REQUIRE(ex);
    CHECK(ex->query().items());

    // B3c: QueryRef reads the item itself.
    const QueryRef lq = QueryRef::of_l2(n->idl_map_.borrow());
    REQUIRE(lq.is_l2());
    CHECK(lq.items().size() == 3);
    CHECK(lq.items()[0].star_qual() == "u");
    CHECK(lq.items()[1].alias() == "x");
    CHECK(lq.items()[1].expr().kind() == EK::column);
    const RangeRef lj = lq.from()[0];
    CHECK(lj.kind() == ast::TableRef::K::join);
    CHECK(lj.left().schema() == "s");
    CHECK(lj.left().only());
    CHECK(lj.left().col_aliases().strings() == std::vector<std::string>{"c"});
    CHECK(lj.right().kind() == ast::TableRef::K::function);
    CHECK(lj.right().name() == "f");
    CHECK(lj.right().ordinality());
    CHECK(lj.right().args().size() == 1);
    CHECK(lq.where().kind() == EK::exists);
    CHECK(lq.where().query().is_l2());
    CHECK(lq.where().query().items().size() == 1);
    // The readings' comparison sees another query.
    auto other = parse_sql("SELECT u.*, a AS y, * FROM ONLY s.t AS u (c) JOIN s.f(1) WITH ORDINALITY AS g ON true WHERE EXISTS (SELECT 1)");
    REQUIRE(other);
    Alike al;
    CHECK(!al.query((*other)[0]->query, lq));

    auto back = l3::l2_query_ast(*doc);
    REQUIRE(back);
    Diff d;
    INFO(d.where);
    CHECK(d.query(&q, back->get()));
    // A target's place moved: the comparison says so.
    auto moved_q = std::make_shared<ast::Query>(**back);   // B3e: a held query is immutable: a copy changed
    moved_q->items[1].pos++;
    Diff moved;
    CHECK(!moved.query(&q, moved_q.get()));
    CHECK(moved.where == "a target: alias, star or place");
}

// B3c: QueryRef's two halves read alike. Every query of the regression inputs L2 holds,
// written by l2_of and read as an L2 item (QueryRef::of_l2), gives its AST's accessors,
// its parts' (ranges, targets, WITH queries, windows, sort keys) and its expressions'
// subqueries, OVERs and ORDER BYs too; every node read an L2 item's.
TEST_CASE("sql l2: B3c, QueryRef reads an L2 query as its AST", "[sql][l2]")
{
    AstParse ast_parse;
    static_assert(l2::code::Query == ir::l3::Query::idl_code && l2::code::Item == ir::l3::Item::idl_code &&
                  l2::code::Cte == ir::l3::Cte::idl_code && l2::code::SortKey == ir::l3::SortKey::idl_code &&
                  l2::code::WindowDef == ir::l3::WindowDef::idl_code && l2::code::FrameBound == ir::l3::FrameBound::idl_code &&
                  l2::code::RelName == ir::l3::RelName::idl_code && l2::code::QueryRange == ir::l3::QueryRange::idl_code &&
                  l2::code::JoinRange == ir::l3::JoinRange::idl_code && l2::code::FuncRange == ir::l3::FuncRange::idl_code &&
                  l2::code::Name == ir::l3::Name::idl_code && l2::code::TypeRef == ir::l3::TypeRef::idl_code &&
                  l2::code::GroupingSet == ir::l3::GroupingSet::idl_code && l2::code::ColDefName == ir::l3::ColDefName::idl_code,
                  "QueryRef's L2 codes are lib/ir/l3.logos's");
    size_t queries = 0, alike = 0, nodes = 0;
    std::map<std::string, std::string> broken;
    for (const auto& f: std::filesystem::directory_iterator(MEMORIA_PGDIFF_INPUTS)) {
        if (f.path().extension() != ".sql") continue;
        std::ifstream in(f.path());
        std::stringstream ss;
        ss << in.rdbuf();
        for (const auto& st: sql_corpus::statements(ss.str())) {
            auto parsed = parse_sql(st);
            if (!parsed) continue;
            Roots roots;
            roots.on_query = [&](QueryRef q) {
                auto doc = l3::l2_of(q);
                if (!doc) return;   // B3b's law counts these
                queries++;
                auto n = ir::l3::Query::view(doc->root_object());
                REQUIRE(n);
                Alike d;
                const QueryRef b = QueryRef::of_l2(n->idl_map_.borrow());
                CHECK(b.is_l2());
                if (!d.query(q, b)) {
                    broken.try_emplace(d.where, f.path().filename().string() + ": " + st);
                    return;
                }
                nodes += d.nodes;
                alike++;
            };
            for (const auto& s: *parsed) {
                if (s) roots.stmt(*s);
            }
        }
    }
    for (const auto& [what, where]: broken) UNSCOPED_INFO(what << "\n    " << where.substr(0, 400));
    CHECK(broken.empty());
    CHECK(alike > 11000);
    WARN(std::format("sql l2 B3c: {} queries, {} read alike ({} expression nodes, every one an L2 item's)", queries, alike, nodes));
}

// B2c2c: the parse writes a SELECT's, INSERT's, UPDATE's and DELETE's expressions as L2
// (an AST node where L2 does not hold it, over L2 operands): every corpus statement's
// expressions read as the AST parse's, accessor by accessor.
TEST_CASE("sql l2: B2c2c, the parse's L2 expressions read as its ASTs", "[sql][l2]")
{
    size_t stmts = 0, roots = 0, nodes = 0, l2_nodes = 0, l2_queries = 0;
    std::map<std::string, std::string> broken;
    for (const auto& f: std::filesystem::directory_iterator(MEMORIA_PGDIFF_INPUTS)) {
        if (f.path().extension() != ".sql") continue;
        std::ifstream in(f.path());
        std::stringstream ss;
        ss << in.rdbuf();
        for (const auto& st: sql_corpus::statements(ss.str())) {
            const std::string where = f.path().filename().string() + ": " + st;
            lower_writes_l2 = false;
            auto a = parse_sql(st);
            lower_writes_l2 = true;
            auto b = parse_sql(st);
            if (bool(a) != bool(b)) {
                broken.try_emplace("the parse's result", where);
                continue;
            }
            if (!a) continue;
            stmts++;
            std::vector<ExprRef> ra, rb;
            Roots wa, wb;
            wa.on = [&](ExprRef e) { ra.push_back(e); };
            wb.on = [&](ExprRef e) { rb.push_back(e); };
            for (const auto& s: *a) {
                if (s) wa.stmt(*s);
            }
            for (const auto& s: *b) {
                if (s) wb.stmt(*s);
            }
            if (ra.size() != rb.size()) {
                broken.try_emplace("the roots' number", where);
                continue;
            }
            for (size_t i = 0; i < ra.size(); i++) {
                Alike d;
                d.l2_only = false;
                roots++;
                if (!d.expr(ra[i], rb[i])) broken.try_emplace(d.where, where);
                nodes += d.nodes;
                l2_nodes += d.l2_nodes;
            }
            // B3d3: a statement's query the parse writes as L2 reads as the AST parse's.
            for (size_t i = 0; i < a->size() && i < b->size(); i++) {
                if (!(*a)[i] || !(*b)[i] || !(*b)[i]->query || !(*b)[i]->query->is_l2()) continue;
                l2_queries++;
                Diff d;
                if (!(*a)[i]->query || !d.query((*a)[i]->query.ast().get(), query_ast(*(*b)[i]->query, (*b)[i]->query.doc()).get())) {
                    broken.try_emplace("the L2 query: " + d.where, where);
                }
            }
        }
    }
    for (const auto& [what, where]: broken) UNSCOPED_INFO(what << "\n    " << where.substr(0, 400));
    CHECK(broken.empty());
    CHECK(l2_nodes > 10000);
    CHECK(l2_queries > 5000);
    WARN(std::format("sql l2 B2c2c: {} statements, {} roots, {} nodes, {} of them L2 items; {} queries L2", stmts, roots, nodes, l2_nodes,
                     l2_queries));
}

// B3e: a query and a FROM item held are immutable; a maker changes its own (QueryM,
// TableRefM) or a copy.
TEST_CASE("sql l2: B3e, a held query is not changed in place", "[sql][l2]")
{
    static_assert(!std::is_assignable_v<decltype((std::declval<const ast::QueryP&>()->locking)), bool>);
    static_assert(!std::is_assignable_v<decltype((std::declval<const ast::TableRefP&>()->lateral)), bool>);
    static_assert(std::is_assignable_v<decltype((std::declval<const ast::QueryM&>()->locking)), bool>);
    static_assert(std::is_same_v<std::remove_cvref_t<decltype(std::declval<const QueryH&>().ast())>, ast::QueryP>);
    static_assert(std::is_convertible_v<ast::QueryM, ast::QueryP> && !std::is_convertible_v<ast::QueryP, ast::QueryM>);
    SUCCEED();
}

// B2c2c: `?` numbered at the script's end by its place, written into its L2 item.
TEST_CASE("sql l2: B2c2c, a question mark parameter numbered in its item", "[sql][l2]")
{
    auto parsed = parse_sql("SELECT ? + 1, $3, ? FROM t WHERE a = ?");
    REQUIRE(parsed);
    const ast::Query& q = *(*parsed)[0]->query.ast();
    const ExprRef sum = *q.items[0].expr;
    REQUIRE(sum.is_l2());
    CHECK(sum.args()[0].kind() == EK::param);
    CHECK(sum.args()[0].param() == 1);
    CHECK(q.items[1].expr->param() == 3);
    CHECK(q.items[2].expr->param() == 2);
    CHECK(q.where->args()[1].param() == 3);
}

// B2c3a: ExprBuilder makes through the one L2 writer: an L2 item over L2 operands (its own
// or the statement's), an AST node over an AST operand; its copies keep their operands.
TEST_CASE("sql l2: B2c3a, the binder's expressions as L2 items", "[sql][l2]")
{
    ExprBuilder b;
    const ExprRef one = b.literal(ast::Lit::integer, "1", 7);
    const ExprRef col = b.column("t", "a", 9);
    REQUIRE(one.is_l2());
    REQUIRE(col.is_l2());
    const ExprRef sum = b.binary("+", col, one, 8);
    REQUIRE(sum.is_l2());
    CHECK(sum.op() == "+");
    CHECK(sum.pos() == 8);
    CHECK(sum.args()[0] == col);
    CHECK(sum.args()[1] == one);
    auto parsed = parse_sql("SELECT x * 2 FROM t");
    REQUIRE(parsed);
    const ExprRef stmt = (*parsed)[0]->query->items()[0].expr();
    REQUIRE(stmt.is_l2());
    const ExprRef cast = b.cast(stmt, ast::TypeName{.name = "numeric"}, 3);
    REQUIRE(cast.is_l2());   // over the statement's item
    CHECK(cast.args()[0] == stmt);
    CHECK(cast.type().name == "numeric");
    const ExprRef again = b.with_args(sum, std::array{one, col});
    REQUIRE(again.is_l2());
    CHECK(again.op() == "+");
    CHECK(again.args()[0] == one);
    CHECK(!(again == sum));
    auto ast_node = std::make_shared<ast::Expr>();
    ast_node->kind = EK::column;
    ast_node->text = "z";
    const ExprRef over_ast = b.unary("-", ExprRef(ast_node), 1);
    CHECK(!over_ast.is_l2());
    CHECK(over_ast.args()[0].id() == ast_node.get());
}

// B2c3b: an ExprH is read, not changed: no implicit AST of it, no pointer to one (the
// deleted members' messages say what to use instead).
static_assert(!std::is_convertible_v<const ExprH&, const ast::ExprP&>);
template <typename H>
concept PointerOf = requires(const H& h) { h.get(); };
static_assert(!PointerOf<ExprH>);

// B2c3b: an edit makes a new tree: the old one as it was, its unchanged subtrees shared,
// an L2 tree's too.
TEST_CASE("sql l2: B2c3b, an edit makes a new tree", "[sql][l2]")
{
    auto parsed = parse_sql("SELECT f(a, b + 1, c) FROM t");
    REQUIRE(parsed);
    const ExprH& e = (*parsed)[0]->query.ast()->items[0].expr;
    REQUIRE(e->is_l2());
    const std::string before = expr_sql_text(*e);
    const ExprH r = renamed_column(e, "b", "z");
    CHECK(expr_sql_text(*e) == before);
    CHECK(expr_sql_text(*r) == "f(a, (z + 1), c)");
    CHECK(!(r->id() == e->id()));
    CHECK(r->args()[0] == e->args()[0]);   // a: shared
    CHECK(r->args()[2] == e->args()[2]);   // c: shared
    CHECK(!(r->args()[1] == e->args()[1]));
    CHECK(r->args()[1].args()[1] == e->args()[1].args()[1]);   // 1: shared
    const ExprH same = renamed_column(e, "nothing", "z");
    CHECK(same->id() == e->id());
    const ExprH q = unqualified(renamed_column(e, "a", "t.x"));
    CHECK(expr_sql_text(*q) == "f(\"t.x\", (b + 1), c)");
    auto qualified = parse_sql("SELECT t.a + t.b FROM t");
    REQUIRE(qualified);
    const ExprH& qe = (*qualified)[0]->query.ast()->items[0].expr;
    CHECK(expr_sql_text(*unqualified(qe)) == "(a + b)");
    CHECK(expr_sql_text(*qe) == "(t.a + t.b)");
}

// B2c3d: a maker's node over another document's items keeps that document (the operands'
// handles gone); a borrowed operand (no document) only a borrowing writer takes.
TEST_CASE("sql l2: B2c3d, an item keeps its operands' documents", "[sql][l2]")
{
    ExprH sum;
    ExprRef col;
    {
        ast::Expr c;
        c.kind = EK::column;
        c.text = "x";
        const ExprH a = make_node(std::move(c));
        ast::Expr one;
        one.kind = EK::literal;
        one.lit = ast::Lit::integer;
        one.text = "1";
        const ExprH b = make_node(std::move(one));
        REQUIRE(a->is_l2());
        REQUIRE(b->is_l2());
        ast::Expr e;
        e.kind = EK::binary;
        e.op = "+";
        e.args = {a, b};
        sum = make_node(std::move(e));
        col = *a;
    }
    REQUIRE(sum->is_l2());
    CHECK(sum->args()[0] == col);
    CHECK(sum->args()[0].text() == "x");
    CHECK(sum->args()[1].text() == "1");
    auto parsed = parse_sql("SELECT y FROM t");
    REQUIRE(parsed);
    const ExprRef y = (*parsed)[0]->query->items()[0].expr();
    REQUIRE(y.is_l2());
    ast::Expr neg;
    neg.kind = EK::unary;
    neg.op = "-";
    neg.args = {borrowed(y)};
    CHECK(!make_node(ast::Expr(neg))->is_l2());   // borrowed: not kept, so not taken
    L2Writer borrowing(true);
    CHECK(borrowing.finish(std::move(neg))->is_l2());
}

// B3a: the binder reads a query through QueryRef and its family; a reference is a view,
// so its identity is the node's id(), never its own address (the deleted operator&'s
// messages say so).
template <typename R>
concept Addressable = requires(const R& r) { &r; };
static_assert(!Addressable<QueryRef>);
static_assert(!Addressable<RangeRef>);
static_assert(!Addressable<ItemRef>);
static_assert(!Addressable<CteRef>);
static_assert(!Addressable<SortRef>);

TEST_CASE("sql l2: B3a, QueryRef reads a query as its AST", "[sql][l2]")
{
    auto parsed = parse_sql(
        "WITH RECURSIVE w(n) AS (SELECT 1) "
        "SELECT DISTINCT ON (a) t.*, a AS x FROM s.t AS u(a, b) JOIN v USING (k), f(1, y => 2) WITH ORDINALITY "
        "WHERE a > 1 GROUP BY a HAVING count(*) > 0 ORDER BY 2 DESC NULLS LAST LIMIT 3 OFFSET 4");
    REQUIRE(parsed);
    const ast::Query& a = *(*parsed)[0]->query.ast();
    const QueryRef q = a;
    CHECK(q.id() == &a);
    CHECK(q.recursive());
    REQUIRE(q.with().size() == 1);
    CHECK(q.with()[0].name() == "w");
    CHECK(q.with()[0].cols().strings() == std::vector<std::string>{"n"});
    CHECK(q.with()[0].query().id() == a.with[0].query.get());
    CHECK(q.with()[0].id() == &a.with[0]);
    REQUIRE(q.distinct_on().size() == 1);
    CHECK(q.distinct_on()[0].id() == a.distinct_on[0]->id());
    REQUIRE(q.items().size() == 2);
    CHECK(q.items()[0].star());
    CHECK(q.items()[0].star_qual() == "t");
    CHECK(q.items()[1].alias() == "x");
    CHECK(q.items()[1].expr().id() == a.items[1].expr->id());
    CHECK(q.items()[1].id() == &a.items[1]);
    REQUIRE(q.from().size() == 2);
    const RangeRef j = q.from()[0];
    CHECK(j.id() == a.from[0].get());
    CHECK(j.kind() == ast::TableRef::K::join);
    CHECK(j.using_cols().strings() == std::vector<std::string>{"k"});
    const RangeRef u = j.left();
    CHECK(u.schema() == "s");
    CHECK(u.name() == "t");
    CHECK(u.alias() == "u");
    CHECK(u.col_aliases().strings() == std::vector<std::string>{"a", "b"});
    CHECK(j.right().name() == "v");
    const RangeRef f = q.from()[1];
    CHECK(f.kind() == ast::TableRef::K::function);
    CHECK(f.ordinality());
    CHECK(f.args().size() == 2);
    CHECK(f.arg_names().strings() == a.from[1]->arg_names);
    CHECK(q.where().id() == a.where->id());
    CHECK(q.group().size() == 1);
    CHECK(q.having().id() == a.having->id());
    REQUIRE(q.order().size() == 1);
    CHECK(q.order()[0].desc());
    CHECK(q.order()[0].nulls() == a.order[0].nulls);
    CHECK(q.order()[0].expr().id() == a.order[0].expr->id());
    CHECK(q.limit().id() == a.limit->id());
    CHECK(q.offset().id() == a.offset->id());
}
