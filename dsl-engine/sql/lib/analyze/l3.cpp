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

#include "l3.hpp"
#include "analyze.hpp"
#include "../front/front.hpp"
#include "../ir/l2_write.hpp"

#include <memoria/sql/parser.hpp>
#include <memoria/sql/collation.hpp>
#include <memoria/sql/range.hpp>

#include <logos/writ/semantics.hpp>

#include <algorithm>
#include <set>
#include <format>

namespace memoria::sql::l3 {

namespace lw = logos::writ;
using logos::idl::overloaded;
using logos::idl::Seq;

ir::Expr Tree::root() const noexcept
{
    auto e = ir::Expr::view(doc_.root_object());
    return e ? *e : ir::Expr{};
}

namespace {

std::optional<uint8_t> flag(bool b) noexcept { return b ? std::optional<uint8_t>(1) : std::nullopt; }
std::optional<std::string_view> text(std::string_view s) noexcept { return s.empty() ? std::nullopt : std::optional<std::string_view>(s); }

// PostgreSQL's attnums of a row's own: its whole row (InvalidAttrNumber), tableoid
// (TableOidAttributeNumber).
constexpr int32_t WholeRow = 0, TableOid = -6;

Unexpected not_held(std::string_view what)
{
    return sql_error("0A000", std::format("{} is not held by a stored expression (L3)", what));
}

// The writer: an AST into the document.
// S4b, S8: references by identifiers. A name with a schema is looked up in it; a bare one
// along the scope's path (a query's: a stored expression has none, stored_names.hpp). Where
// a temporary object is found first, the name stays a name.
std::vector<uint64_t> lookup_schemas(const Catalog& c, const std::vector<uint64_t>* path, std::string_view schema)
{
    if (schema.empty()) return path ? *path : std::vector<uint64_t>{};
    if (schema == "pg_temp") {   // the session's
        for (const auto& [n, o]: c.schemas) {
            if (temp_id(o)) return {o};
        }
        return {};
    }
    auto it = c.schemas.find(schema);
    return it == c.schemas.end() ? std::vector<uint64_t>{} : std::vector<uint64_t>{it->second};
}

std::string schema_name_of(const Catalog& c, uint64_t oid)
{
    for (const auto& [n, o]: c.schemas) {
        if (o == oid) return n;
    }
    return {};
}

std::optional<uint64_t> relation_rid(const Catalog& c, std::string_view text, const std::vector<uint64_t>* path)
{
    const auto parts = name_parts(text);
    if (parts.empty() || parts.size() > 2) return std::nullopt;
    for (uint64_t sc: lookup_schemas(c, path, parts.size() == 2 ? std::string_view(parts[0]) : std::string_view())) {
        const auto key = rel_key(sc, parts.back());
        uint64_t rid = 0;
        if (auto x = c.tables.find(key); x != c.tables.end()) rid = x->second->oid;
        else if (auto v = c.views.find(key); v != c.views.end()) rid = v->second.oid;
        else if (auto q = c.sequences.find(key); q != c.sequences.end()) rid = q->second->oid;
        else if (auto i = c.indexes.find(key); i != c.indexes.end()) rid = i->second.oid;
        if (rid) return rid;
    }
    return std::nullopt;
}

// A relation's name as regclass reads it, with its schema.
std::optional<std::string> relation_text(const Catalog& c, uint64_t rid)
{
    auto named = [&](uint64_t schema, const std::string& name) {
        const auto sn = temp_id(rid) || temp_id(schema) ? std::string("pg_temp") : schema_name_of(c, schema);
        return sn.empty() ? sql_ident(name) : sql_ident(sn) + "." + sql_ident(name);
    };
    for (const auto& [k, x]: c.tables) if (x->oid == rid) return named(x->schema, x->name);
    for (const auto& [k, v]: c.views) if (v.oid == rid) return named(v.schema, v.name);
    for (const auto& [k, q]: c.sequences) if (q->oid == rid) return named(q->schema, q->name);
    for (const auto& [k, i]: c.indexes) if (i.oid == rid) return named(i.schema, i.name);
    return std::nullopt;
}

std::optional<std::pair<uint64_t, uint8_t>> user_type_rid(const Catalog& c, const TypeName& tn, const std::vector<uint64_t>* path)
{
    std::string_view name = tn.name;
    uint8_t dims = 0;
    while (name.ends_with("[]")) {
        name.remove_suffix(2);
        dims++;
    }
    TypeName base;
    base.name = std::string(name);
    if (type_named(base, nullptr)) return std::nullopt;   // a built-in's
    std::string_view schema;
    if (const auto dot = name.rfind('.'); dot != std::string_view::npos) {
        schema = name.substr(0, dot);
        name = name.substr(dot + 1);
    }
    for (uint64_t sc: lookup_schemas(c, path, schema)) {
        auto it = c.types.find(rel_key(sc, name));
        if (it == c.types.end() || it->second->name != name) continue;
        if (temp_id(it->second->oid)) return std::nullopt;
        return std::pair{it->second->oid, dims};
    }
    return std::nullopt;
}

// A type's name with its schema.
std::optional<std::string> user_type_text(const Catalog& c, uint64_t rid, uint8_t dims)
{
    for (const auto& [k, u]: c.types) {
        if (u->oid != rid) continue;
        const auto sn = schema_name_of(c, u->schema);
        std::string r = sn.empty() ? u->name : sn + "." + u->name;
        for (uint8_t i = 0; i < dims; i++) r += "[]";
        return r;
    }
    return std::nullopt;
}

// S10: the names of the fields of a composite type, of a table's row (none: no such type).
std::optional<std::vector<std::string>> field_names(const Catalog& c, uint64_t rid)
{
    std::vector<std::string> r;
    for (const auto& [k, u]: c.types) {
        if (u->oid != rid) continue;
        for (const auto& a: u->attrs) r.push_back(a.name);
        return r;
    }
    for (const auto& [k, t]: c.tables) {
        if (t->oid != rid) continue;
        for (const auto& x: t->cols) r.push_back(x.name);
        return r;
    }
    for (const auto& [k, v]: c.views) {
        if (v.oid == rid) return v.cols;
    }
    return std::nullopt;
}

// A user function's name with its schema.
std::optional<std::string> function_text(const Catalog& c, uint64_t rid)
{
    auto it = c.functions.find(rid);
    if (it == c.functions.end()) return std::nullopt;
    const auto sn = temp_id(rid) || temp_id(it->second->schema) ? std::string("pg_temp") : schema_name_of(c, it->second->schema);
    return sn.empty() ? it->second->name : sn + "." + it->second->name;
}

class Writer {
public:
    Expected<ir::TypeRef> type_ref(const TypeName& t) { return type(t); }
    Writer(lw::WritCtr& doc, const Scope& s): doc_(doc), s_(s) {}

    // B1: an expression (L2's: sql-ir's L2Writer, B3f1).
    Expected<ir::Expr> expr(ExprRef e) { return node(e); }

    // A clause of a call or a SQL/JSON aggregate (OVER, FILTER, ORDER BY): a query's.
    bool clauses() const noexcept { return in_query(); }

    Expected<ir::Expr> node(ExprRef e)
    {
        switch (e.kind()) {
            case EK::literal: {
                LOGOS_TRY(auto n, ir::Lit::make(doc_));
                LOGOS_TRY_VOID(n.set_kind(uint8_t(e.lit())));
                LOGOS_TRY_VOID(n.set_text(text(e.text())));
                return ir::Expr(n);
            }
            case EK::column: return column(e);
            case EK::unary: {
                LOGOS_TRY(auto n, ir::Unary::make(doc_));
                LOGOS_TRY_VOID(n.set_op(e.op()));
                LOGOS_TRY(auto a, arg(e, 0));
                LOGOS_TRY_VOID(n.set_arg(a));
                return ir::Expr(n);
            }
            case EK::binary: {
                LOGOS_TRY(auto n, ir::Binary::make(doc_));
                LOGOS_TRY_VOID(n.set_op(e.op()));
                LOGOS_TRY(auto l, arg(e, 0));
                LOGOS_TRY(auto r, arg(e, 1));
                LOGOS_TRY_VOID(n.set_lhs(l));
                LOGOS_TRY_VOID(n.set_rhs(r));
                return ir::Expr(n);
            }
            case EK::func: {
                if (e.over() && !clauses()) return not_held("a window function");
                if ((e.filter() || !e.agg_order().empty()) && !clauses()) return not_held("an aggregate's FILTER or ORDER BY");
                LOGOS_TRY(auto n, ir::Func::make(doc_));
                LOGOS_TRY_VOID(n.set_name(e.op()));
                if (e.op() == "\x01field_set" || e.op() == "\x01multiassign") { LOGOS_TRY_VOID(n.set_text(e.text())); }   // S9c: SET c.f, SET (a, b)
                if (e.op() == "\x01field_set") { LOGOS_TRY_VOID(n.set_of(rid(field_owner(e.args()[0])))); }   // S10
                LOGOS_TRY(auto as, sequence_call(e) ? sequence_args(e) : list(e.args(), 0));
                LOGOS_TRY_VOID(n.set_args(as));
                LOGOS_TRY_VOID(n.set_distinct(flag(e.distinct())));
                LOGOS_TRY_VOID(n.set_star(flag(e.star())));
                if (!e.arg_names().empty()) {
                    LOGOS_TRY(auto ns, names(e.arg_names()));
                    LOGOS_TRY_VOID(n.set_arg_names(ns));
                }
                if (e.variadic() >= 0) { LOGOS_TRY_VOID(n.set_variadic(int32_t(e.variadic()))); }
                if (clauses()) { LOGOS_TRY_VOID(n.set_sql_syntax(flag(e.sql_syntax()))); }
                if (in_query()) {
                    // M3 Q2: the function the binder chose (none: a built-in).
                    if (auto rid = recorded_function(e)) {
                        LOGOS_TRY_VOID(n.set_fn_rid(*rid));
                        // Its RID names it: its name without the schema it was written with.
                        if (const size_t d = e.op().rfind('.'); d != std::string::npos) { LOGOS_TRY_VOID(n.set_name(e.op().substr(d + 1))); }
                    }
                    if (e.over()) {
                        LOGOS_TRY(auto w, window(e.over()));
                        LOGOS_TRY_VOID(n.set_over(w));
                    }
                    if (e.filter()) {
                        LOGOS_TRY(auto f, expr(e.filter()));
                        LOGOS_TRY_VOID(n.set_filter(f));
                    }
                    if (!e.agg_order().empty()) {
                        LOGOS_TRY(auto ks, sort_keys(Sorts(e.agg_order())));
                        LOGOS_TRY_VOID(n.set_agg_order(ks));
                    }
                    if (e.within_group()) { LOGOS_TRY_VOID(n.set_within_group(flag(true))); }
                }
                else if (s_.cat) {
                    // (A policy's outside its subqueries: the binder's choice too.) S9: the one
                    // the expression has.
                    if (auto rid = s_.rec ? recorded_function(e) : fn_rid_of(e.fn_rid())) {
                        LOGOS_TRY_VOID(n.set_fn_rid(*rid));
                        // Its whole name: a load reads tables before functions.
                        if (auto x = function_text(*s_.cat, *rid)) { LOGOS_TRY_VOID(n.set_name(*x)); }
                    }
                }
                return ir::Expr(n);
            }
            case EK::case_: {
                LOGOS_TRY(auto n, ir::Case::make(doc_));
                if (!e.args().empty() && e.args()[0]) {
                    LOGOS_TRY(auto o, expr(e.args()[0]));
                    LOGOS_TRY_VOID(n.set_operand(o));
                }
                LOGOS_TRY(auto ws, list(e.args(), 1));
                LOGOS_TRY_VOID(n.set_whens(ws));
                if (e.else_()) {
                    LOGOS_TRY(auto x, expr(e.else_()));
                    LOGOS_TRY_VOID(n.set_otherwise(x));
                }
                return ir::Expr(n);
            }
            case EK::cast: {
                LOGOS_TRY(auto n, ir::Cast::make(doc_));
                const ExprRef x = e.args().empty() ? ExprRef() : e.args()[0];
                if (s_.cat && x && x.kind() == EK::literal && x.lit() == Lit::string && e.type().name == "regclass") {
                    // S4b: 'name'::regclass, the relation by its RID.
                    LOGOS_TRY(auto l, relation_literal(x));
                    LOGOS_TRY_VOID(n.set_arg(ir::Expr(l)));
                    LOGOS_TRY(auto t, type(e.type()));
                    LOGOS_TRY_VOID(n.set_ty(t));
                    return ir::Expr(n);
                }
                LOGOS_TRY(auto a, arg(e, 0));
                LOGOS_TRY_VOID(n.set_arg(a));
                LOGOS_TRY(auto t, type(e.type()));
                LOGOS_TRY_VOID(n.set_ty(t));
                return ir::Expr(n);
            }
            case EK::is: {
                LOGOS_TRY(auto n, ir::Is::make(doc_));
                LOGOS_TRY(auto a, arg(e, 0));
                LOGOS_TRY_VOID(n.set_arg(a));
                LOGOS_TRY_VOID(n.set_what(e.op()));
                if (e.args().size() > 1 && e.args()[1]) {
                    LOGOS_TRY(auto r, expr(e.args()[1]));
                    LOGOS_TRY_VOID(n.set_rhs(r));
                }
                LOGOS_TRY_VOID(n.set_negated(flag(e.negated())));
                return ir::Expr(n);
            }
            case EK::between: {
                LOGOS_TRY(auto n, ir::Between::make(doc_));
                LOGOS_TRY(auto a, arg(e, 0));
                LOGOS_TRY(auto lo, arg(e, 1));
                LOGOS_TRY(auto hi, arg(e, 2));
                LOGOS_TRY_VOID(n.set_arg(a));
                LOGOS_TRY_VOID(n.set_lo(lo));
                LOGOS_TRY_VOID(n.set_hi(hi));
                LOGOS_TRY_VOID(n.set_negated(flag(e.negated())));
                LOGOS_TRY_VOID(n.set_symmetric(flag(e.symmetric())));
                return ir::Expr(n);
            }
            case EK::in_list: {
                LOGOS_TRY(auto n, ir::InList::make(doc_));
                LOGOS_TRY(auto a, arg(e, 0));
                LOGOS_TRY_VOID(n.set_arg(a));
                LOGOS_TRY(auto xs, list(e.args(), 1));
                LOGOS_TRY_VOID(n.set_items(xs));
                LOGOS_TRY_VOID(n.set_negated(flag(e.negated())));
                return ir::Expr(n);
            }
            case EK::like: {
                LOGOS_TRY(auto n, ir::Like::make(doc_));
                LOGOS_TRY_VOID(n.set_op(e.op()));
                LOGOS_TRY(auto a, arg(e, 0));
                LOGOS_TRY(auto p, arg(e, 1));
                LOGOS_TRY_VOID(n.set_arg(a));
                LOGOS_TRY_VOID(n.set_pattern(p));
                if (e.args().size() > 2 && e.args()[2]) {
                    LOGOS_TRY(auto x, expr(e.args()[2]));
                    LOGOS_TRY_VOID(n.set_escape(x));
                }
                LOGOS_TRY_VOID(n.set_negated(flag(e.negated())));
                return ir::Expr(n);
            }
            case EK::row: {
                LOGOS_TRY(auto n, ir::Row::make(doc_));
                LOGOS_TRY(auto xs, list(e.args(), 0));
                LOGOS_TRY_VOID(n.set_items(xs));
                LOGOS_TRY_VOID(n.set_bare(flag(e.parens() && e.args().size() > 1)));
                return ir::Expr(n);
            }
            case EK::array: {
                if (e.query() && s_.rec) return sublink(e, 4);
                if (e.query()) return not_held("ARRAY(subquery)");
                LOGOS_TRY(auto n, ir::Array::make(doc_));
                LOGOS_TRY(auto xs, list(e.args(), 0));
                LOGOS_TRY_VOID(n.set_items(xs));
                return ir::Expr(n);
            }
            case EK::subscript: {
                LOGOS_TRY(auto n, ir::Subscript::make(doc_));
                const size_t base = e.spec() ? 0 : 1;   // S9c: an assignment's has no base
                if (e.spec()) { LOGOS_TRY_VOID(n.set_spec(flag(true))); }
                else {
                    LOGOS_TRY(auto a, arg(e, 0));
                    LOGOS_TRY_VOID(n.set_arg(a));
                }
                if (e.args().size() > base && e.args()[base]) {
                    LOGOS_TRY(auto lo, expr(e.args()[base]));
                    LOGOS_TRY_VOID(n.set_lo(lo));
                }
                if (e.args().size() > base + 1 && e.args()[base + 1]) {
                    LOGOS_TRY(auto hi, expr(e.args()[base + 1]));
                    LOGOS_TRY_VOID(n.set_hi(hi));
                }
                LOGOS_TRY_VOID(n.set_slice(flag(e.star())));
                LOGOS_TRY_VOID(n.set_parens(flag(e.parens())));
                return ir::Expr(n);
            }
            case EK::any_array: {
                LOGOS_TRY(auto n, ir::AnyArray::make(doc_));
                LOGOS_TRY_VOID(n.set_op(e.op()));
                LOGOS_TRY(auto l, arg(e, 0));
                LOGOS_TRY(auto r, arg(e, 1));
                LOGOS_TRY_VOID(n.set_lhs(l));
                LOGOS_TRY_VOID(n.set_rhs(r));
                LOGOS_TRY_VOID(n.set_all(flag(e.text() == "all")));
                return ir::Expr(n);
            }
            case EK::field: {
                if (s_.rec && !e.star()) {
                    // S10: (t).a of a whole row is its column.
                    if (const Resolution* r = resolution(e.id()); r && r->kind == Resolution::K::column) return var(*r);
                }
                if (e.args().empty()) return sql_error("XX000", "an L3 expression's operand is missing");
                const auto of = rid(s_.rec ? field_owner(e.args()[0]) : e.of());
                if (in_query() && !e.star() && e.args()[0] && e.args()[0].kind() == EK::param) {
                    // ($1).f is r.f, r the parameter: one ArgRef with its field.
                    LOGOS_TRY(auto n, ir::ArgRef::make(doc_));
                    LOGOS_TRY_VOID(n.set_n(int32_t(e.args()[0].param() - 1)));
                    LOGOS_TRY_VOID(n.set_field(std::string_view(e.text())));
                    LOGOS_TRY_VOID(n.set_of(of));
                    return ir::Expr(n);
                }
                LOGOS_TRY(auto a, arg(e, 0));
                if (auto r = a.get_if<ir::ArgRef>(); in_query() && !e.star() && r && !r->field()) {
                    // (p).f, p a parameter by its name: r.f too (as ($1).f, Q5's law).
                    LOGOS_TRY(auto n, ir::ArgRef::make(doc_));
                    LOGOS_TRY_VOID(n.set_n(r->n()));
                    LOGOS_TRY_VOID(n.set_field(std::string_view(e.text())));
                    LOGOS_TRY_VOID(n.set_of(of));
                    return ir::Expr(n);
                }
                LOGOS_TRY(auto n, ir::Field::make(doc_));
                LOGOS_TRY_VOID(n.set_arg(a));
                LOGOS_TRY_VOID(n.set_name(e.text()));
                LOGOS_TRY_VOID(n.set_of(of));
                return ir::Expr(n);
            }
            case EK::collate: {
                LOGOS_TRY(auto n, ir::Collate::make(doc_));
                LOGOS_TRY(auto a, arg(e, 0));
                LOGOS_TRY_VOID(n.set_arg(a));
                LOGOS_TRY_VOID(n.set_name(e.text()));
                return ir::Expr(n);
            }
            case EK::json_ctor:
            case EK::is_json: {
                LOGOS_TRY(auto n, json(e));
                return ir::Expr(n);
            }
            case EK::param: {
                if (!in_query()) return not_held("a parameter");
                LOGOS_TRY(auto n, ir::ArgRef::make(doc_));
                LOGOS_TRY_VOID(n.set_n(int32_t(e.param() - 1)));
                return ir::Expr(n);
            }
            case EK::in_query:
            case EK::exists:
            case EK::subquery: {
                if (!s_.rec) return not_held("a subquery");
                return sublink(e, e.kind() == EK::exists ? 1 : e.kind() == EK::subquery ? 2 : 3);
            }
            case EK::default_: return not_held("DEFAULT");
        }
        return not_held("an expression of this kind");
    }

    // ---- M3 Q2: queries (docs/sql-stored-queries-design.md, Q-D2), their names by the
    // binder's record.

    // A query: its level the writer's (levels_), its ranges numbered in its FROM tree's
    // preorder before any of its expressions is written.
    Expected<ir::Query> query(QueryRef q)
    {
        if (!s_.rec || !s_.cat) return sql_error("XX000", "an L3 query is written with the binder's record and a catalog");
        LOGOS_TRY(auto n, ir::Query::make(doc_));
        levels_.push_back(Level{q.id(), {}});
        struct Pop {
            std::vector<Level>& l;
            ~Pop() { l.pop_back(); }
        } pop{levels_};
        for (const auto& t: q.from()) {
            if (t) collect(t, levels_.back().ranges);
        }
        if (!q.with().empty()) {
            LOGOS_TRY(auto cs, Seq<ir::Cte>::make(doc_, q.with().size()));
            for (const auto& c: q.with()) {
                if (c.modifies() || !c.query()) return not_held("a data-modifying WITH query");
                LOGOS_TRY(auto x, ir::Cte::make(doc_));
                LOGOS_TRY_VOID(x.set_name(c.name()));
                if (!c.cols().empty()) {
                    LOGOS_TRY(auto ns, names(c.cols()));
                    LOGOS_TRY_VOID(x.set_cols(ns));
                }
                LOGOS_TRY(auto cq, query(c.query()));
                LOGOS_TRY_VOID(x.set_query(cq));
                LOGOS_TRY_VOID(cs.push_back(x));
            }
            LOGOS_TRY_VOID(n.set_ctes(cs));
        }
        LOGOS_TRY_VOID(n.set_recursive(flag(q.recursive())));
        if (q.op() != SetOp::none) {
            if (!q.left() || !q.right()) return sql_error("XX000", "an L3 set operation's side is missing");
            LOGOS_TRY_VOID(n.set_setop(uint8_t(q.op())));
            LOGOS_TRY_VOID(n.set_all(flag(q.all())));
            LOGOS_TRY(auto l, query(q.left()));
            LOGOS_TRY(auto r, query(q.right()));
            LOGOS_TRY_VOID(n.set_lhs(l));
            LOGOS_TRY_VOID(n.set_rhs(r));
        }
        else if (q.is_values()) {
            LOGOS_TRY(auto rows, Seq<ir::Row>::make(doc_, std::max<size_t>(1, q.values().size())));
            for (const auto& row: q.values()) {
                LOGOS_TRY(auto r, ir::Row::make(doc_));
                LOGOS_TRY(auto xs, values_row(row));
                LOGOS_TRY_VOID(r.set_items(xs));
                LOGOS_TRY_VOID(rows.push_back(r));
            }
            LOGOS_TRY_VOID(n.set_rows(rows));
        }
        else if (q.modify()) {
            LOGOS_TRY_VOID(modify(q, n));
        }
        else {
            LOGOS_TRY_VOID(select(q, n));
        }
        if (!q.order().empty()) {
            LOGOS_TRY(auto ks, sort_keys(q.order()));
            LOGOS_TRY_VOID(n.set_order_by(ks));
        }
        if (q.limit()) {
            LOGOS_TRY(auto x, expr(q.limit()));
            LOGOS_TRY_VOID(n.set_limit(x));
        }
        if (q.offset()) {
            LOGOS_TRY(auto x, expr(q.offset()));
            LOGOS_TRY_VOID(n.set_offset(x));
        }
        LOGOS_TRY_VOID(n.set_with_ties(flag(q.with_ties())));
        if (q.locking()) { LOGOS_TRY_VOID(locks(q, n)); }
        LOGOS_TRY_VOID(n.set_is_return(flag(q.is_return())));
        return n;
    }

private:
    // S20: the ranges that a query's locking clauses lock, by their numbers; a set operation's
    // clauses one lock of both sides. None locked: no clause.
    Expected<void> locks(QueryRef q, ir::Query& n)
    {
        const auto rec = s_.rec->locked.find(q.id());
        if (rec == s_.rec->locked.end()) return sql_error("XX000", "the binder's record has no locks of a query's FOR UPDATE");
        std::vector<LockedRange> of = rec->second;
        if (q.op() != SetOp::none) {
            auto& all = of.emplace_back();
            for (const RowLockRef l: q.locks()) {
                all.strength = std::max(all.strength, l.strength());
                all.wait = std::max(all.wait, l.wait());
            }
        }
        if (of.empty()) return {};
        LOGOS_TRY(auto ls, Seq<ir::RowLock>::make(doc_, of.size()));
        for (const auto& l: of) {
            LOGOS_TRY(auto x, ir::RowLock::make(doc_));
            LOGOS_TRY_VOID(x.set_strength(l.strength));
            if (l.wait) { LOGOS_TRY_VOID(x.set_wait(l.wait)); }
            if (l.range) {
                const auto& rs = levels_.back().ranges;
                const auto it = std::ranges::find_if(rs, [&](RangeRef r) { return r.id() == l.range; });
                if (it == rs.end()) return sql_error("XX000", "a locked range is not of its query");
                LOGOS_TRY_VOID(x.set_range(uint32_t(it - rs.begin())));
            }
            LOGOS_TRY_VOID(ls.push_back(x));
        }
        LOGOS_TRY_VOID(n.set_locks(ls));
        return n.set_locking(uint8_t(1));
    }

    // The alias of a locked subquery that has none, for the clause to name it (PostgreSQL's).
    std::string lock_alias(RangeRef t) const
    {
        const auto& lv = levels_.back();
        const auto rec = s_.rec->locked.find(lv.q);
        if (rec == s_.rec->locked.end() || !std::ranges::contains(rec->second, t.id(), &LockedRange::range)) return {};
        size_t before = 0;   // such subqueries before it
        for (const auto& r: lv.ranges) {
            if (r.id() == t.id()) break;
            before += r.kind() == ast::TableRef::K::subquery && r.alias().empty() && std::ranges::contains(rec->second, r.id(), &LockedRange::range);
        }
        std::string name = "unnamed_subquery";
        for (size_t i = 0;; i++) {
            if (i) name = std::format("unnamed_subquery_{}", i);
            const bool taken = std::ranges::any_of(lv.ranges, [&](RangeRef r) { return r.alias() == name || (r.alias().empty() && r.name() == name); });
            if (!taken && !before--) return name;
        }
    }

    // An INSERT's VALUES may say DEFAULT (S9c).
    Expected<Seq<ir::Expr>> values_row(Exprs row)
    {
        LOGOS_TRY(auto r, Seq<ir::Expr>::make(doc_, std::max<size_t>(1, row.size())));
        for (const ExprRef e: row) {
            if (e.kind() == EK::default_) {
                LOGOS_TRY(auto d, ir::DefaultExpr::make(doc_));
                LOGOS_TRY_VOID(r.push_back(ir::Expr(d)));
                continue;
            }
            LOGOS_TRY(auto x, expr(e));
            LOGOS_TRY_VOID(r.push_back(x));
        }
        return r;
    }

    struct Level {
        const void* q{};   // the query's id()
        std::vector<RangeRef> ranges;   // its FROM tree's, in preorder
    };
    std::vector<Level> levels_;

    bool in_query() const noexcept { return s_.rec && !levels_.empty(); }

    static void collect(RangeRef t, std::vector<RangeRef>& out)
    {
        out.push_back(t);
        if (t.kind() != ast::TableRef::K::join) return;
        if (t.left()) collect(t.left(), out);
        if (t.right()) collect(t.right(), out);
    }

    const Table* table_by_rid(uint64_t rid) const
    {
        for (const auto& [k, t]: s_.cat->tables) {
            if (t->oid == rid) return t.get();
        }
        return nullptr;
    }

    const Resolution* resolution(const void* node) const
    {
        auto it = s_.rec->nodes.find(node);
        return it == s_.rec->nodes.end() ? nullptr : &it->second;
    }

    Expected<void> select(QueryRef q, ir::Query& n)
    {
        LOGOS_TRY_VOID(n.set_distinct(flag(q.distinct())));
        if (!q.distinct_on().empty()) {
            LOGOS_TRY(auto xs, list(q.distinct_on(), 0));
            LOGOS_TRY_VOID(n.set_distinct_on(xs));
        }
        LOGOS_TRY_VOID(targets(q, n));
        LOGOS_TRY_VOID(ranges(q, n));
        return select_clauses(q, n);
    }

    Expected<void> ranges(QueryRef q, ir::Query& n)
    {
        if (q.from().empty()) return {};
        LOGOS_TRY(auto rs, Seq<ir::Range>::make(doc_, q.from().size()));
        for (const auto& t: q.from()) {
            if (!t) return sql_error("XX000", "an L3 query's range is missing");
            LOGOS_TRY(auto r, range(t));
            LOGOS_TRY_VOID(rs.push_back(r));
        }
        return n.set_ranges(rs);
    }

    // S9c (Q13): a query that writes: its ranges, RETURNING, WHERE (ON), what it does.
    Expected<void> modify(QueryRef q, ir::Query& n)
    {
        const ModifyRef m = q.modify();
        LOGOS_TRY_VOID(ranges(q, n));
        if (!q.items().empty()) { LOGOS_TRY_VOID(targets(q, n)); }
        if (q.where()) {
            LOGOS_TRY(auto x, expr(q.where()));
            LOGOS_TRY_VOID(n.set_cond(x));
        }
        LOGOS_TRY(auto x, ir::Modify::make(doc_));
        LOGOS_TRY_VOID(x.set_command(uint8_t(m.command())));
        if (m.overriding()) { LOGOS_TRY_VOID(x.set_overriding(uint8_t(m.overriding()))); }
        if (!m.sets().empty()) {
            LOGOS_TRY(auto xs, assigns(m.sets()));
            LOGOS_TRY_VOID(x.set_sets(xs));
        }
        if (const QueryRef src = m.source()) {
            if (m.sets().empty()) {
                // No column list: the first of the target's, as many as the source has.
                size_t width = 0;
                if (src.is_values()) width = src.values()[0].size();
                else if (auto it = s_.rec->outputs.find(src.id()); it != s_.rec->outputs.end()) width = it->second.size();
                else return sql_error("XX000", "the binder's record has no output names of an INSERT's query");
                LOGOS_TRY(auto xs, Seq<ir::Assign>::make(doc_, std::max<size_t>(1, width)));
                const Resolution* to = resolution(q.from()[0].id());
                const Table* tab = to ? table_by_rid(to->rid) : nullptr;
                for (size_t i = 0; i < width; i++) {
                    if (tab && i >= tab->cols.size()) return sql_error("XX000", "an INSERT's query has more columns than its table");
                    LOGOS_TRY(auto a, ir::Assign::make(doc_));
                    LOGOS_TRY_VOID(a.set_attnum(tab ? int32_t(attnum_of(*tab, i)) : int32_t(i + 1)));
                    LOGOS_TRY_VOID(xs.push_back(a));
                }
                LOGOS_TRY_VOID(x.set_sets(xs));
            }
            LOGOS_TRY(auto sq, query(src));
            LOGOS_TRY_VOID(x.set_source(sq));
        }
        if (m.conflict()) { LOGOS_TRY_VOID(x.set_conflict(uint8_t(m.conflict()))); }
        if (!m.keys().empty()) {
            LOGOS_TRY(auto ks, list(m.keys(), 0));
            LOGOS_TRY_VOID(x.set_keys(ks));
        }
        if (m.keys_cond()) {
            LOGOS_TRY(auto c, expr(m.keys_cond()));
            LOGOS_TRY_VOID(x.set_keys_cond(c));
        }
        if (!m.constraint().empty()) { LOGOS_TRY_VOID(x.set_constraint(m.constraint())); }
        if (!m.conflict_sets().empty()) {
            LOGOS_TRY(auto xs, assigns(m.conflict_sets()));
            LOGOS_TRY_VOID(x.set_conflict_sets(xs));
        }
        if (m.conflict_cond()) {
            LOGOS_TRY(auto c, expr(m.conflict_cond()));
            LOGOS_TRY_VOID(x.set_conflict_cond(c));
        }
        if (!m.whens().empty()) {
            LOGOS_TRY(auto ws, Seq<ir::ModifyWhen>::make(doc_, m.whens().size()));
            for (const ModifyWhenRef w: m.whens()) {
                LOGOS_TRY(auto y, ir::ModifyWhen::make(doc_));
                LOGOS_TRY_VOID(y.set_matched(uint8_t(w.match())));
                if (w.cond()) {
                    LOGOS_TRY(auto c, expr(w.cond()));
                    LOGOS_TRY_VOID(y.set_cond(c));
                }
                LOGOS_TRY_VOID(y.set_action(uint8_t(w.action())));
                if (!w.sets().empty()) {
                    LOGOS_TRY(auto xs, assigns(w.sets()));
                    LOGOS_TRY_VOID(y.set_sets(xs));
                }
                if (w.overriding()) { LOGOS_TRY_VOID(y.set_overriding(uint8_t(w.overriding()))); }
                LOGOS_TRY_VOID(ws.push_back(y));
            }
            LOGOS_TRY_VOID(x.set_whens(ws));
        }
        return n.set_modify(x);
    }

    Expected<Seq<ir::Assign>> assigns(Assigns xs)
    {
        LOGOS_TRY(auto r, Seq<ir::Assign>::make(doc_, std::max<size_t>(1, xs.size())));
        for (const AssignRef a: xs) {
            LOGOS_TRY(auto x, ir::Assign::make(doc_));
            LOGOS_TRY_VOID(x.set_attnum(a.attnum()));
            if (const ExprRef v = a.value()) {
                if (v.kind() == EK::default_) {
                    LOGOS_TRY(auto d, ir::DefaultExpr::make(doc_));
                    LOGOS_TRY_VOID(x.set_value(ir::Expr(d)));
                }
                else {
                    LOGOS_TRY(auto e, expr(v));
                    LOGOS_TRY_VOID(x.set_value(e));
                }
            }
            if (!a.fields().empty()) {
                LOGOS_TRY(auto ns, fields(a));
                LOGOS_TRY_VOID(x.set_fields(ns));
            }
            if (!a.subs().empty()) {
                LOGOS_TRY(auto ss, list(a.subs(), 0));
                LOGOS_TRY_VOID(x.set_subs(ss));
            }
            LOGOS_TRY_VOID(r.push_back(x));
        }
        return r;
    }

    // L3's targets: the binder's names, its expansion of `*`.
    Expected<void> targets(QueryRef q, ir::Query& n)
    {
        const auto out = s_.rec->outputs.find(q.id());
        if (out == s_.rec->outputs.end()) return sql_error("XX000", "the binder's record has no output names of a query");
        const auto& outs = out->second;
        LOGOS_TRY(auto ts, Seq<ir::Target>::make(doc_, std::max<size_t>(1, outs.size())));
        size_t k = 0;
        auto target = [&](const ir::Expr& x) -> Expected<void> {
            if (k >= outs.size()) return sql_error("XX000", "a query's targets outnumber the binder's output names");
            LOGOS_TRY(auto t, ir::Target::make(doc_));
            LOGOS_TRY_VOID(t.set_expr(x));
            LOGOS_TRY_VOID(t.set_name(outs[k++]));
            return ts.push_back(t);
        };
        for (const auto& it: q.items()) {
            if (it.star()) {
                auto st = s_.rec->stars.find(it.id());
                if (st == s_.rec->stars.end()) return sql_error("XX000", "the binder's record has no columns of a `*`");
                for (const auto& r: st->second) {
                    LOGOS_TRY(auto v, var(r));
                    LOGOS_TRY_VOID(target(v));
                }
                continue;
            }
            if (!it.expr()) return sql_error("XX000", "an L3 query's target is missing");
            if (it.expr().kind() == EK::field && it.expr().star()) {
                // (x).*: a target a field, x written again for each (PostgreSQL's expansion).
                auto st = s_.rec->stars.find(it.id());
                if (st == s_.rec->stars.end() || it.expr().args().empty()) return sql_error("XX000", "the binder's record has no fields of a (x).*");
                if (!st->second.empty() && st->second[0].kind == Resolution::K::column) {   // a range's: t.*
                    for (const auto& r: st->second) {
                        LOGOS_TRY(auto v, var(r));
                        LOGOS_TRY_VOID(target(v));
                    }
                    continue;
                }
                const auto of = rid(field_owner(it.expr().args()[0]));
                for (size_t i = 0; i < st->second.size(); i++) {
                    LOGOS_TRY(auto f, ir::Field::make(doc_));
                    LOGOS_TRY(auto a, arg(it.expr(), 0));
                    LOGOS_TRY_VOID(f.set_arg(a));
                    if (k >= outs.size()) return sql_error("XX000", "a query's targets outnumber the binder's output names");
                    LOGOS_TRY_VOID(f.set_name(outs[k]));
                    LOGOS_TRY_VOID(f.set_star(uint32_t(i == 0 ? st->second.size() : 0)));
                    LOGOS_TRY_VOID(f.set_of(of));
                    LOGOS_TRY_VOID(target(ir::Expr(f)));
                }
                continue;
            }
            LOGOS_TRY(auto x, expr(it.expr()));
            LOGOS_TRY_VOID(target(x));
        }
        if (k != outs.size()) return sql_error("XX000", "the binder's output names outnumber a query's targets");
        return n.set_targets(ts);
    }

    // WHERE, GROUP BY, HAVING, WINDOW.
    Expected<void> select_clauses(QueryRef q, ir::Query& n)
    {
        if (q.where()) {
            LOGOS_TRY(auto x, expr(q.where()));
            LOGOS_TRY_VOID(n.set_cond(x));
        }
        // Grouping sets name GROUP BY's expressions by their ordinals: each expression
        // once (ROLLUP (a, b) and GROUPING SETS ((a, b), (a), ()), as the printer writes it,
        // one tree). L2's as parsed.
        std::vector<int> group_at(q.group().size());
        if (!q.group().empty()) {
            LOGOS_TRY(auto xs, Seq<ir::Expr>::make(doc_, q.group().size()));
            std::vector<ir::Expr> kept;
            for (size_t i = 0; i < q.group().size(); i++) {
                if (!q.group()[i]) return sql_error("XX000", "a GROUP BY expression is missing");
                LOGOS_TRY(auto x, expr(q.group()[i]));
                group_at[i] = int(kept.size());
                if (q.has_grouping_sets()) {
                    for (size_t j = 0; j < kept.size(); j++) {
                        if (lw::writ_equal(x.idl_map().to_anyval(), kept[j].idl_map().to_anyval())) {
                            group_at[i] = int(j);
                            break;
                        }
                    }
                }
                if (group_at[i] == int(kept.size())) {
                    kept.push_back(x);
                    LOGOS_TRY_VOID(xs.push_back(x));
                }
            }
            LOGOS_TRY_VOID(n.set_group_by(xs));
        }
        if (q.has_grouping_sets()) {
            const auto sets = q.grouping_sets();
            LOGOS_TRY(auto gs, Seq<ir::GroupingSet>::make(doc_, sets.size()));
            for (const auto& set: sets) {
                LOGOS_TRY(auto g, ir::GroupingSet::make(doc_));
                LOGOS_TRY(auto is, Seq<ir::Ordinal>::make(doc_, std::max<size_t>(1, set.size())));
                for (int i: set) {
                    if (i < 0 || size_t(i) >= group_at.size()) return sql_error("XX000", "a grouping set names no GROUP BY expression");
                    LOGOS_TRY(auto o, ir::Ordinal::make(doc_));
                    LOGOS_TRY_VOID(o.set_n(int32_t(group_at[size_t(i)])));
                    LOGOS_TRY_VOID(is.push_back(o));
                }
                LOGOS_TRY_VOID(g.set_items(is));
                LOGOS_TRY_VOID(gs.push_back(g));
            }
            LOGOS_TRY_VOID(n.set_grouping_sets(gs));
        }
        if (q.having()) {
            LOGOS_TRY(auto x, expr(q.having()));
            LOGOS_TRY_VOID(n.set_having(x));
        }
        if (!q.windows().empty()) {
            LOGOS_TRY(auto ws, Seq<ir::WindowDef>::make(doc_, q.windows().size()));
            for (const WindowRef w: q.windows()) {
                LOGOS_TRY(auto x, window(w));
                LOGOS_TRY_VOID(ws.push_back(x));
            }
            LOGOS_TRY_VOID(n.set_windows(ws));
        }
        return {};
    }

    Expected<ir::Range> range(RangeRef t)
    {
        // Columns of one name in a range (unnest(a, b)'s two "unnest") are named apart
        // (unnest, unnest_1), as ruleutils names them, so that each Var names its own: its
        // columns and their aliases are those names, as the query's printed text has them
        // (Q2b; a range with no alias of its own has none to put them under).
        std::vector<std::string> bound_cols;
        if (auto it = s_.rec->columns.find(t.id()); it != s_.rec->columns.end()) bound_cols = it->second;
        const bool aliasable = t.kind() == ast::TableRef::K::function || t.kind() == ast::TableRef::K::table || !t.alias().empty();
        std::optional<std::vector<std::string>> apart;
        if (aliasable) {
            std::set<std::string> seen;
            bool dup = false;
            for (const auto& c: bound_cols) dup = dup || !seen.insert(c).second;
            if (dup) {
                std::set<std::string> used;
                apart.emplace();
                for (const auto& c: bound_cols) {
                    std::string u = c;
                    for (int i = 1; used.contains(u); i++) u = std::format("{}_{}", c, i);
                    used.insert(u);
                    apart->push_back(u);
                }
                bound_cols = *apart;
            }
        }
        auto aliases = [&](auto& x) -> Expected<void> {
            // A FROM function's alias by default is its name: one written so is none.
            const bool default_alias = t.kind() == ast::TableRef::K::function && t.alias() == t.name();
            const bool unnamed = t.kind() == ast::TableRef::K::subquery && t.alias().empty();
            LOGOS_TRY_VOID(x.set_alias(text(default_alias ? std::string() : unnamed ? lock_alias(t) : std::string(t.alias()))));
            // S10: a function's columns are all named: what gives them their names (a type's
            // fields, the function's own name) may be renamed, the query's columns are not.
            const bool all = t.kind() == ast::TableRef::K::function && !t.has_jtable() && !t.has_col_defs();
            const std::vector<std::string> ca = apart ? *apart : all ? bound_cols : t.col_aliases().strings();
            if (!ca.empty()) {
                LOGOS_TRY(auto ns, names(ca));
                LOGOS_TRY_VOID(x.set_col_aliases(ns));
            }
            return {};
        };
        auto cols = [&]() -> Expected<Seq<ir::Name>> { return names(bound_cols); };
        switch (t.kind()) {
            case ast::TableRef::K::table: {
                const Resolution* r = resolution(t.id());
                if (!r) return sql_error("XX000", std::format("the binder's record does not resolve relation \"{}\"", t.name()));
                if (r->kind == Resolution::K::relation) {
                    LOGOS_TRY(auto x, ir::RelRange::make(doc_));
                    LOGOS_TRY_VOID(x.set_rid(r->rid));
                    LOGOS_TRY_VOID(aliases(x));
                    LOGOS_TRY_VOID(x.set_only(flag(t.only())));
                    if (!table_by_rid(r->rid)) {
                        LOGOS_TRY(auto cs, cols());
                        LOGOS_TRY_VOID(x.set_cols(cs));
                    }
                    return ir::Range(x);
                }
                if (r->kind == Resolution::K::system) {
                    LOGOS_TRY(auto x, ir::SysRange::make(doc_));
                    LOGOS_TRY_VOID(x.set_schema_name(text(t.schema())));
                    LOGOS_TRY_VOID(x.set_name(t.name()));
                    LOGOS_TRY_VOID(aliases(x));
                    LOGOS_TRY(auto cs, cols());
                    LOGOS_TRY_VOID(x.set_cols(cs));
                    return ir::Range(x);
                }
                if (r->kind == Resolution::K::cte) {
                    LOGOS_TRY(auto x, ir::CteRange::make(doc_));
                    LOGOS_TRY_VOID(x.set_name(t.name()));
                    LOGOS_TRY_VOID(aliases(x));
                    LOGOS_TRY(auto cs, cols());
                    LOGOS_TRY_VOID(x.set_cols(cs));
                    return ir::Range(x);
                }
                return sql_error("XX000", std::format("the binder's record resolves relation \"{}\" as no relation", t.name()));
            }
            case ast::TableRef::K::subquery: {
                if (!t.query()) return sql_error("XX000", "an L3 subquery range's query is missing");
                LOGOS_TRY(auto x, ir::QueryRange::make(doc_));
                LOGOS_TRY(auto sq, query(t.query()));
                LOGOS_TRY_VOID(x.set_query(sq));
                LOGOS_TRY_VOID(aliases(x));
                LOGOS_TRY_VOID(x.set_lateral(flag(t.lateral())));
                LOGOS_TRY(auto cs, cols());
                LOGOS_TRY_VOID(x.set_cols(cs));
                return ir::Range(x);
            }
            case ast::TableRef::K::join: {
                if (!t.left() || !t.right()) return sql_error("XX000", "an L3 join's side is missing");
                LOGOS_TRY(auto x, ir::JoinRange::make(doc_));
                // S19: USING and NATURAL by their columns. NATURAL of no common column is a cross
                // join, an outer one ON true.
                const auto merged = s_.rec->merged.find(t.id());
                if (merged == s_.rec->merged.end() && (t.natural() || !t.using_cols().empty())) {
                    return sql_error("XX000", "the binder's record has no columns of a join's USING");
                }
                const bool common = merged != s_.rec->merged.end() && !merged->second.empty();
                const bool none = t.natural() && !common;
                LOGOS_TRY_VOID(x.set_kind(uint8_t(none && t.join() == JoinKind::inner ? JoinKind::cross : t.join())));
                LOGOS_TRY(auto l, range(t.left()));
                LOGOS_TRY(auto r, range(t.right()));
                LOGOS_TRY_VOID(x.set_lhs(l));
                LOGOS_TRY_VOID(x.set_rhs(r));
                if (t.on()) {
                    LOGOS_TRY(auto on, expr(t.on()));
                    LOGOS_TRY_VOID(x.set_on(on));
                }
                if (none && t.join() != JoinKind::inner && t.join() != JoinKind::cross) {
                    LOGOS_TRY(auto on, ir::Lit::make(doc_));
                    LOGOS_TRY_VOID(on.set_kind(uint8_t(Lit::boolean)));
                    LOGOS_TRY_VOID(on.set_text(text("true")));
                    LOGOS_TRY_VOID(x.set_on(ir::Expr(on)));
                }
                if (common) {
                    LOGOS_TRY(auto ms, Seq<ir::MergedCol>::make(doc_, merged->second.size()));
                    for (const auto& m: merged->second) {
                        LOGOS_TRY(auto c, ir::MergedCol::make(doc_));
                        LOGOS_TRY_VOID(c.set_name(m.name));
                        LOGOS_TRY(auto lv, own_var(m.left));
                        LOGOS_TRY(auto rv, own_var(m.right));
                        if (!lv || !rv) return sql_error("XX000", "a join's USING column is not one of the query's ranges'");
                        LOGOS_TRY_VOID(c.set_lhs(*lv));
                        LOGOS_TRY_VOID(c.set_rhs(*rv));
                        LOGOS_TRY_VOID(ms.push_back(c));
                    }
                    LOGOS_TRY_VOID(x.set_merged(ms));
                }
                LOGOS_TRY_VOID(aliases(x));
                LOGOS_TRY(auto cs, cols());
                LOGOS_TRY_VOID(x.set_cols(cs));
                return ir::Range(x);
            }
            case ast::TableRef::K::program: {
                LOGOS_TRY(auto x, ir::ProgramRange::make(doc_));
                const RangeRef p = s_.rec->program(t);       // QC1: what is kept lacks nothing
                if (std::string_view(p.program_kinds()).empty()) return sql_error("XX000", "the binder's record has no whole program");
                LOGOS_TRY_VOID(x.set_text(p.program_text()));
                const auto inputs = p.program_inputs();
                LOGOS_TRY(auto is, Seq<ir::ProgramInput>::make(doc_, std::max<size_t>(1, inputs.size())));
                for (const auto& in: inputs) {
                    LOGOS_TRY(auto i, ir::ProgramInput::make(doc_));
                    LOGOS_TRY(auto sq, query(in.query));
                    LOGOS_TRY_VOID(i.set_query(sq));
                    LOGOS_TRY_VOID(i.set_words(in.words));
                    LOGOS_TRY_VOID(is.push_back(i));
                }
                LOGOS_TRY_VOID(x.set_inputs(is));
                LOGOS_TRY_VOID(aliases(x));
                LOGOS_TRY(auto cs, names(p.program_cols().strings()));
                LOGOS_TRY_VOID(x.set_cols(cs));
                LOGOS_TRY_VOID(x.set_kinds(p.program_kinds()));
                return ir::Range(x);
            }
            case ast::TableRef::K::function: {
                if (t.has_jtable()) {
                    LOGOS_TRY(auto x, json_table(t));
                    LOGOS_TRY_VOID(aliases(x));
                    return ir::Range(x);
                }
                LOGOS_TRY(auto f, ir::Func::make(doc_));
                const Resolution* fr = resolution(t.id());
                const bool by_rid = fr && fr->kind == Resolution::K::function && fr->rid;
                LOGOS_TRY_VOID(f.set_name(t.schema().empty() || by_rid ? t.name() : t.schema() + "." + t.name()));   // a RID names it
                LOGOS_TRY(auto as, list(t.args(), 0));
                LOGOS_TRY_VOID(f.set_args(as));
                if (!t.arg_names().empty()) {
                    LOGOS_TRY(auto ns, names(t.arg_names()));
                    LOGOS_TRY_VOID(f.set_arg_names(ns));
                }
                if (t.variadic() >= 0) { LOGOS_TRY_VOID(f.set_variadic(int32_t(t.variadic()))); }
                if (const Resolution* r = resolution(t.id()); r && r->kind == Resolution::K::function && r->rid) {
                    LOGOS_TRY_VOID(f.set_fn_rid(r->rid));
                }
                LOGOS_TRY(auto x, ir::FuncRange::make(doc_));
                LOGOS_TRY_VOID(x.set_call(f));
                LOGOS_TRY_VOID(aliases(x));
                LOGOS_TRY(auto cs, given(t, bound_cols));
                LOGOS_TRY_VOID(x.set_cols(cs));
                if (t.has_col_defs()) {
                    LOGOS_TRY(auto ds, Seq<ir::ColDefName>::make(doc_, std::max<size_t>(1, t.col_defs().size())));
                    for (const auto& d: t.col_defs()) {
                        LOGOS_TRY(auto c, ir::ColDefName::make(doc_));
                        LOGOS_TRY_VOID(c.set_name(d.name));
                        LOGOS_TRY(auto ty, type(d.type));
                        LOGOS_TRY_VOID(c.set_ty(ty));
                        LOGOS_TRY_VOID(ds.push_back(c));
                    }
                    LOGOS_TRY_VOID(x.set_col_defs(ds));
                }
                LOGOS_TRY_VOID(x.set_ordinality(flag(t.ordinality())));
                return ir::Range(x);
            }
        }
        return sql_error("XX000", "an L3 range of no kind");
    }

    // JSON_TABLE (Q8c): L2's item, its expressions resolved. Its columns' names are its
    // columns' (the reader finds them there).
    Expected<ir::JsonTableRange> json_table(RangeRef t)
    {
        const auto jt = t.jtable();
        LOGOS_TRY(auto x, ir::JsonTableRange::make(doc_));
        LOGOS_TRY(auto c, expr(ExprRef(jt->context)));
        LOGOS_TRY_VOID(x.set_context(c));
        LOGOS_TRY(auto f, format(jt->format));
        LOGOS_TRY_VOID(x.set_format(f));
        LOGOS_TRY(auto p, expr(ExprRef(jt->path)));
        LOGOS_TRY_VOID(x.set_path(p));
        LOGOS_TRY_VOID(x.set_path_name(text(jt->path_name)));
        if (!jt->names.empty()) {
            LOGOS_TRY(auto ns, names(jt->names));
            LOGOS_TRY_VOID(x.set_names(ns));
            LOGOS_TRY(auto ps, list(jt->passing, 0));
            LOGOS_TRY_VOID(x.set_passing(ps));
            LOGOS_TRY(auto fs, formats(jt->formats));
            LOGOS_TRY_VOID(x.set_formats(fs));
        }
        LOGOS_TRY(auto oe, behavior(jt->on_error));
        LOGOS_TRY_VOID(x.set_on_error(oe));
        LOGOS_TRY(auto cs, json_table_cols(jt->cols));
        LOGOS_TRY_VOID(x.set_cols(cs));
        return x;
    }

    Expected<Seq<ir::JsonTableCol>> json_table_cols(const std::vector<JsonTableCol>& cs)
    {
        LOGOS_TRY(auto r, Seq<ir::JsonTableCol>::make(doc_, std::max<size_t>(1, cs.size())));
        for (const auto& c: cs) {
            LOGOS_TRY(auto x, ir::JsonTableCol::make(doc_));
            LOGOS_TRY_VOID(x.set_kind(uint8_t(c.kind)));
            LOGOS_TRY_VOID(x.set_name(text(c.name)));
            if (c.call) {
                LOGOS_TRY(auto f, json(ExprRef(c.call)));
                LOGOS_TRY_VOID(x.set_func(f));
            }
            LOGOS_TRY_VOID(x.set_path(text(c.path)));
            if (c.kind == JsonTableCol::K::nested) {
                LOGOS_TRY(auto sub, json_table_cols(c.cols));
                LOGOS_TRY_VOID(x.set_cols(sub));
            }
            LOGOS_TRY_VOID(r.push_back(x));
        }
        return r;
    }

    // A column of a range the binder resolved: its level's distance, its range's number.
    Expected<ir::Expr> var(const Resolution& r)
    {
        LOGOS_TRY(auto v, own_var(r));
        if (v) return ir::Expr(*v);
        // Q4: the policy's table's column, from inside its subquery.
        LOGOS_TRY(auto n, ir::ColRef::make(doc_));
        LOGOS_TRY_VOID(n.set_attnum(r.col == -1 ? WholeRow : r.col == -2 ? TableOid : attnum_of(*s_.table, size_t(r.col))));
        return ir::Expr(n);
    }

    // None: a policy's table's, which is no range of the query.
    Expected<std::optional<ir::Var>> own_var(const Resolution& r)
    {
        size_t li = levels_.size();
        while (li > 0 && levels_[li - 1].q != r.level) li--;
        if (li == 0 && !r.level && !r.range && s_.table && !s_.trigger && !s_.domain) return std::optional<ir::Var>();
        if (li == 0) return sql_error("XX000", "a column's level is not one of the query's levels");
        const auto& rs = levels_[li - 1].ranges;
        const auto at = std::ranges::find(rs, r.range, &RangeRef::id);
        if (at == rs.end()) return sql_error("XX000", "a column's range is not one of its level's");
        int32_t attno = r.col == -1 ? WholeRow : r.col == -2 ? TableOid : r.col + 1;
        if (r.col >= 0 && at->kind() == ast::TableRef::K::table) {
            if (const Resolution* rr = resolution(at->id()); rr && rr->kind == Resolution::K::relation) {
                if (const Table* tab = table_by_rid(rr->rid)) attno = attnum_of(*tab, size_t(r.col));
            }
        }
        LOGOS_TRY(auto v, ir::Var::make(doc_));
        const uint32_t up = uint32_t(levels_.size() - li);
        if (up) { LOGOS_TRY_VOID(v.set_up(up)); }
        LOGOS_TRY_VOID(v.set_range(uint32_t(at - rs.begin())));
        LOGOS_TRY_VOID(v.set_attno(attno));
        return std::optional<ir::Var>(v);
    }

    Expected<ir::Expr> query_column(ExprRef e)
    {
        const Resolution* r = resolution(e.id());
        if (!r) return sql_error("XX000", std::format("the binder's record does not resolve column \"{}\"", e.text()));
        switch (r->kind) {
            case Resolution::K::column: return var(*r);
            case Resolution::K::param: {
                LOGOS_TRY(auto n, ir::ArgRef::make(doc_));
                LOGOS_TRY_VOID(n.set_n(int32_t(r->col)));
                if (r->rid) {
                    LOGOS_TRY_VOID(n.set_field(std::string_view(e.text())));
                    const uint64_t of = s_.cat ? composite_rid(*s_.cat, SqlType{TypeId::record, r->shape}) : 0;
                    LOGOS_TRY_VOID(n.set_of(rid(of ? of : param_row(r->col))));
                }
                return ir::Expr(n);
            }
            case Resolution::K::output: {
                LOGOS_TRY(auto n, ir::OutputRef::make(doc_));
                LOGOS_TRY_VOID(n.set_n(int32_t(r->col)));
                return ir::Expr(n);
            }
            default: break;
        }
        return sql_error("XX000", std::format("the binder's record resolves column \"{}\" as no column", e.text()));
    }

    // kind: 1 EXISTS, 2 a scalar subquery, 3 IN / ANY / ALL, 4 ARRAY(query).
    Expected<ir::Expr> sublink(ExprRef e, uint8_t kind)
    {
        if (!e.query()) return sql_error("XX000", "an L3 subquery's query is missing");
        LOGOS_TRY(auto n, ir::SubLink::make(doc_));
        LOGOS_TRY_VOID(n.set_kind(kind));
        if (kind == 3) {
            LOGOS_TRY(auto l, arg(e, 0));
            LOGOS_TRY_VOID(n.set_lhs(l));
            LOGOS_TRY_VOID(n.set_op(text(e.op())));
            LOGOS_TRY_VOID(n.set_quant(text(e.text())));
        }
        LOGOS_TRY_VOID(n.set_negated(flag(e.negated())));
        LOGOS_TRY(auto q, query(e.query()));
        LOGOS_TRY_VOID(n.set_query(q));
        return ir::Expr(n);
    }

    Expected<Seq<ir::SortKey>> sort_keys(Sorts xs)
    {
        LOGOS_TRY(auto r, Seq<ir::SortKey>::make(doc_, std::max<size_t>(1, xs.size())));
        for (const SortRef o: xs) {
            if (!o.expr()) return sql_error("XX000", "an L3 sort key's expression is missing");
            LOGOS_TRY(auto k, ir::SortKey::make(doc_));
            LOGOS_TRY(auto x, expr(o.expr()));
            LOGOS_TRY_VOID(k.set_expr(x));
            LOGOS_TRY_VOID(k.set_desc(flag(o.desc())));
            if (o.nulls()) { LOGOS_TRY_VOID(k.set_nulls(uint8_t(o.nulls()))); }
            LOGOS_TRY_VOID(r.push_back(k));
        }
        return r;
    }

    // A window: an OVER's, or a WINDOW clause's entry (its name).
    Expected<ir::WindowDef> window(WindowRef w)
    {
        LOGOS_TRY(auto n, ir::WindowDef::make(doc_));
        LOGOS_TRY_VOID(n.set_name(text(w.name())));
        LOGOS_TRY_VOID(n.set_base(text(w.ref())));
        if (const Exprs ps = w.partition(); !ps.empty()) {
            LOGOS_TRY(auto xs, list(ps, 0));
            LOGOS_TRY_VOID(n.set_partition(xs));
        }
        if (!w.order().empty()) {
            LOGOS_TRY(auto ks, sort_keys(w.order()));
            LOGOS_TRY_VOID(n.set_order_by(ks));
        }
        if (w.mode() != FrameMode::none) {
            LOGOS_TRY_VOID(n.set_mode(uint8_t(w.mode())));
            auto bound = [&](const WindowRef::Bound& b) -> Expected<ir::FrameBound> {
                LOGOS_TRY(auto x, ir::FrameBound::make(doc_));
                LOGOS_TRY_VOID(x.set_kind(uint8_t(b.kind)));
                if (b.n) {
                    LOGOS_TRY(auto o, expr(b.n));
                    LOGOS_TRY_VOID(x.set_offset(o));
                }
                return x;
            };
            LOGOS_TRY(auto st, bound(w.start()));
            LOGOS_TRY(auto en, bound(w.end()));
            LOGOS_TRY_VOID(n.set_start(st));
            LOGOS_TRY_VOID(n.set_end(en));
        }
        if (w.exclude()) { LOGOS_TRY_VOID(n.set_exclude(uint8_t(w.exclude()))); }
        LOGOS_TRY_VOID(n.set_between(flag(w.between())));
        LOGOS_TRY_VOID(n.set_bare(flag(w.bare())));
        return n;
    }

    Expected<ir::Expr> arg(ExprRef e, size_t i)
    {
        if (i >= e.args().size() || !e.args()[i]) return sql_error("XX000", "an L3 expression's operand is missing");
        return expr(e.args()[i]);
    }

    // M3 Q6: nextval('s'), currval's, setval's: in a query, a policy or a body (a record
    // given), the built-in's literal argument is a regclass constant (PostgreSQL's): its
    // relation by RID, as 's'::regclass's (followed by a rename, a dependency).
    bool sequence_call(ExprRef e) const
    {
        if (!s_.rec || !s_.cat || e.args().empty() || !e.args()[0] || e.args()[0].kind() != EK::literal || e.args()[0].lit() != Lit::string) return false;
        std::string op(e.op());
        for (auto& c: op) c = char(std::tolower(uint8_t(c)));
        if (op.starts_with("pg_catalog.")) op = op.substr(11);
        if (op != "nextval" && op != "currval" && op != "setval") return false;
        auto it = s_.rec->nodes.find(e.id());
        return it == s_.rec->nodes.end() || it->second.kind != Resolution::K::function || !it->second.rid;   // not a user function
    }

    // The user function the binder chose for the call (none: a built-in).
    std::optional<uint64_t> recorded_function(ExprRef e) const
    {
        auto it = s_.rec->nodes.find(e.id());
        if (it == s_.rec->nodes.end() || it->second.kind != Resolution::K::function || !it->second.rid) return fn_rid_of(e.fn_rid());
        return it->second.rid;
    }
    static std::optional<uint64_t> fn_rid_of(uint64_t rid) { return rid ? std::optional(rid) : std::nullopt; }

    // 'name' where it is a relation's (regclass): the relation by its RID, the text its name
    // with its schema (as the reader gives it), however it is written.
    Expected<ir::Lit> relation_literal(ExprRef x)
    {
        LOGOS_TRY(auto l, ir::Lit::make(doc_));
        LOGOS_TRY_VOID(l.set_kind(uint8_t(x.lit())));
        const auto rid = relation_rid(*s_.cat, x.text(), s_.path);
        LOGOS_TRY_VOID(l.set_text(text(relation_whole_name(*s_.cat, x.text(), s_.path))));
        if (rid) { LOGOS_TRY_VOID(l.set_rel(*rid)); }
        return l;
    }

    Expected<Seq<ir::Expr>> sequence_args(ExprRef e)
    {
        LOGOS_TRY(auto r, Seq<ir::Expr>::make(doc_, e.args().size()));
        ExprRef x = e.args()[0];
        LOGOS_TRY(auto l, relation_literal(x));
        LOGOS_TRY_VOID(r.push_back(ir::Expr(l)));
        for (size_t i = 1; i < e.args().size(); i++) {
            if (!e.args()[i]) return sql_error("XX000", "an L3 expression's list item is missing");
            LOGOS_TRY(auto a, expr(e.args()[i]));
            LOGOS_TRY_VOID(r.push_back(a));
        }
        return r;
    }

    // An expression's operands (ExprRef::Args) or a statement's list (ExprHs).
    Expected<Seq<ir::Expr>> list(const auto& xs, size_t from)
    {
        LOGOS_TRY(auto r, Seq<ir::Expr>::make(doc_, std::max<size_t>(1, xs.size() - std::min(from, xs.size()))));
        for (size_t i = from; i < xs.size(); i++) {
            const ExprRef e = xs[i];
            if (!e) return sql_error("XX000", "an L3 expression's list item is missing");
            LOGOS_TRY(auto x, expr(e));
            LOGOS_TRY_VOID(r.push_back(x));
        }
        return r;
    }

    static std::optional<uint64_t> rid(uint64_t r) { return r ? std::optional(r) : std::nullopt; }

    // S10: the type whose field `x` is asked for, by its RID (0: an unnamed row's).
    uint64_t field_owner(ExprRef x) const
    {
        if (!s_.rec || !s_.cat || !x) return 0;
        const Resolution* r = resolution(x.id());
        if (x.kind() == EK::param) return owner_of(x, param_row(x.param() - 1));
        return owner_of(x, r && r->kind == Resolution::K::param && !r->rid ? param_row(r->col) : 0);
    }
    uint64_t owner_of(ExprRef x, uint64_t row) const { return row ? row : l3::field_owner(*s_.cat, *s_.rec, x.id()); }
    // A body's parameter's row type: its table's RID (0: none).
    uint64_t param_row(int i) const { return s_.params && i >= 0 && size_t(i) < s_.params->size() ? (*s_.params)[size_t(i)] : 0; }

    // S11: the columns a function in FROM gives: its type's fields, by their names and the
    // type; what is none (a scalar, WITH ORDINALITY's) by the query's name.
    Expected<Seq<ir::Name>> given(RangeRef t, const std::vector<std::string>& cols)
    {
        LOGOS_TRY(auto r, names(cols));
        const uint64_t of = s_.rec && s_.cat && !t.has_col_defs() ? l3::field_owner(*s_.cat, *s_.rec, t.id()) : 0;
        const auto fs = of ? field_names(*s_.cat, of) : std::nullopt;
        if (!fs || fs->size() > r.size()) return r;
        for (size_t i = 0; i < fs->size(); i++) {
            ir::Name n = r[i];
            LOGOS_TRY_VOID(n.set_text((*fs)[i]));
            LOGOS_TRY_VOID(n.set_of(rid(of)));
        }
        return r;
    }

    // An assignment's path of fields, each name with the type it is a field of.
    Expected<Seq<ir::Name>> fields(AssignRef a)
    {
        LOGOS_TRY(auto r, names(a.fields()));
        if (!s_.rec || !s_.cat) return r;
        const auto at = s_.rec->types.find(a.id());
        if (at == s_.rec->types.end()) return r;
        SqlType t = at->second;
        for (uint64_t i = 0; i < r.size(); i++) {
            ir::Name n = r[i];
            LOGOS_TRY_VOID(n.set_of(rid(composite_rid(*s_.cat, t))));
            if (t.id != TypeId::record) break;
            const auto fs = record_shape_fields(t.mod);
            const auto f = std::ranges::find(fs, n.text(), &RecordField::name);
            if (f == fs.end()) break;
            t = f->type;
        }
        return r;
    }

    Expected<Seq<ir::Name>> names(const auto& xs)   // names, or NameRefs
    {
        LOGOS_TRY(auto r, Seq<ir::Name>::make(doc_, xs.size()));
        for (const auto& x: xs) {
            LOGOS_TRY(auto n, ir::Name::make(doc_));
            LOGOS_TRY_VOID(n.set_text(x));
            LOGOS_TRY_VOID(r.push_back(n));
        }
        return r;
    }

    Expected<ir::TypeRef> type(const TypeName& t)
    {
        LOGOS_TRY(auto n, ir::TypeRef::make(doc_));
        // A user type's: by its RID, its name the catalog's (as the reader gives it), not
        // as written: `public.mood` and `mood` are one type, so one definition (a dump's
        // qualified names read back the same, msqld.pg_dump).
        const auto u = s_.cat ? user_type_rid(*s_.cat, t, s_.path) : std::nullopt;
        std::optional<std::string> shown = u ? user_type_text(*s_.cat, u->first, u->second) : std::nullopt;
        LOGOS_TRY_VOID(n.set_name(shown ? std::string_view(*shown) : std::string_view(t.name)));
        if (t.m1 >= 0) { LOGOS_TRY_VOID(n.set_m1(t.m1)); }
        if (t.m2 != NoMod) { LOGOS_TRY_VOID(n.set_m2(t.m2)); }
        LOGOS_TRY_VOID(n.set_collation(text(t.collation)));
        if (u) {
            LOGOS_TRY_VOID(n.set_user(u->first));
            if (u->second) { LOGOS_TRY_VOID(n.set_dims(u->second)); }
        }
        return n;
    }

    Expected<ir::Expr> column(ExprRef e)
    {
        if (in_query()) return query_column(e);
        if (s_.trigger) return trigger_column(e);
        if (s_.domain) {
            if (!e.qual().empty() || e.text() != "value") return sql_error("42703", std::format("column \"{}\" does not exist", e.text()));
            LOGOS_TRY(auto n, ir::ColRef::make(doc_));
            LOGOS_TRY_VOID(n.set_attnum(0));
            return ir::Expr(n);
        }
        // A qualifier names the one table in scope (the binder refused another): the
        // table's name then, which a rename does not rewrite.
        const Table& t = *s_.table;
        auto ref = [&](int32_t attnum) -> Expected<ir::Expr> {
            LOGOS_TRY(auto n, ir::ColRef::make(doc_));
            LOGOS_TRY_VOID(n.set_attnum(attnum));
            return ir::Expr(n);
        };
        if (e.star()) {
            if (e.text() == t.name) return ref(WholeRow);
            return sql_error("42P01", std::format("missing FROM-clause entry for table \"{}\"", e.text()));
        }
        for (size_t i = 0; i < t.cols.size(); i++) {
            if (t.cols[i].name == e.text()) return ref(attnum_of(t, i));
        }
        if (e.text() == "tableoid") return ref(TableOid);
        if (e.qual().empty() && e.text() == t.name) return ref(WholeRow);
        return sql_error("42703", std::format("column \"{}\" does not exist", e.text()));
    }

    // NEW.x, OLD.x: the table's column x of that row; NEW, OLD: the row.
    Expected<ir::Expr> trigger_column(ExprRef e)
    {
        auto side_of = [](std::string_view q) -> uint8_t { return q == "new" ? 1 : q == "old" ? 2 : 0; };
        LOGOS_TRY(auto n, ir::ColRef::make(doc_));
        if (e.qual().empty()) {
            const uint8_t side = side_of(e.text());   // new and new.* alike
            if (!side) return not_held("a WHEN's column of no row");
            LOGOS_TRY_VOID(n.set_attnum(WholeRow));
            LOGOS_TRY_VOID(n.set_side(side));
            return ir::Expr(n);
        }
        const uint8_t side = side_of(e.qual());
        if (!side) return not_held("a WHEN's column of no row");
        const Table& t = *s_.table;
        const bool tableoid = e.text() == "tableoid" && t.find("tableoid") < 0;
        if (tableoid) {
            LOGOS_TRY_VOID(n.set_attnum(TableOid));
            LOGOS_TRY_VOID(n.set_side(side));
            return ir::Expr(n);
        }
        for (size_t i = 0; i < t.cols.size(); i++) {
            if (t.cols[i].name != e.text()) continue;
            LOGOS_TRY_VOID(n.set_attnum(attnum_of(t, i)));
            LOGOS_TRY_VOID(n.set_side(side));
            return ir::Expr(n);
        }
        return sql_error("42703", std::format("column \"{}\" does not exist", e.text()));
    }

    Expected<std::optional<ir::JsonFormat>> format(const JsonFormat& f)
    {
        if (!f.json && f.encoding.empty()) return std::optional<ir::JsonFormat>{};
        LOGOS_TRY(auto n, ir::JsonFormat::make(doc_));
        LOGOS_TRY_VOID(n.set_json(flag(f.json)));
        LOGOS_TRY_VOID(n.set_encoding(text(f.encoding)));
        return std::optional<ir::JsonFormat>(n);
    }

    Expected<std::optional<ir::JsonBehavior>> behavior(const JsonClause::Behavior& b)
    {
        if (b.kind.empty()) return std::optional<ir::JsonBehavior>{};
        LOGOS_TRY(auto n, ir::JsonBehavior::make(doc_));
        LOGOS_TRY_VOID(n.set_kind(b.kind));
        if (b.def >= 0) { LOGOS_TRY_VOID(n.set_def(int32_t(b.def))); }
        return std::optional<ir::JsonBehavior>(n);
    }

    Expected<Seq<ir::JsonFormat>> formats(const std::vector<JsonFormat>& xs)
    {
        LOGOS_TRY(auto r, Seq<ir::JsonFormat>::make(doc_, std::max<size_t>(1, xs.size())));
        for (const auto& f: xs) {
            LOGOS_TRY(auto x, ir::JsonFormat::make(doc_));
            LOGOS_TRY_VOID(x.set_json(flag(f.json)));
            LOGOS_TRY_VOID(x.set_encoding(text(f.encoding)));
            LOGOS_TRY_VOID(r.push_back(x));
        }
        return r;
    }

    Expected<ir::Json> json(ExprRef e)
    {
        if (e.query() && !s_.rec) return not_held("JSON_ARRAY(subquery)");
        if ((e.filter() || e.over() || !e.agg_order().empty()) && !clauses()) return not_held("a SQL/JSON aggregate");
        const auto jp = e.json();
        if (!jp) return sql_error("XX000", "an SQL/JSON expression without its clauses");
        const auto& j = *jp;
        LOGOS_TRY(auto n, ir::Json::make(doc_));
        if (e.query()) {
            LOGOS_TRY(auto q, query(e.query()));
            LOGOS_TRY_VOID(n.set_query(q));
        }
        if (!e.agg_order().empty()) {
            LOGOS_TRY(auto ks, sort_keys(Sorts(e.agg_order())));
            LOGOS_TRY_VOID(n.set_agg_order(ks));
        }
        if (e.filter()) {
            LOGOS_TRY(auto f, expr(e.filter()));
            LOGOS_TRY_VOID(n.set_filter(f));
        }
        if (e.over()) {
            LOGOS_TRY(auto w, window(e.over()));
            LOGOS_TRY_VOID(n.set_over(w));
        }
        LOGOS_TRY_VOID(n.set_is_json(flag(e.kind() == EK::is_json)));
        LOGOS_TRY_VOID(n.set_form(j.form));
        // A JSON_TABLE column's: the places of the operands it has none of (L2's).
        std::vector<ExprRef> given;
        std::vector<int64_t> holes;
        for (size_t i = 0; i < e.args().size(); i++) {
            if (e.args()[i]) given.push_back(e.args()[i]);
            else holes.push_back(int64_t(i));
        }
        LOGOS_TRY(auto as, list(given, 0));
        LOGOS_TRY_VOID(n.set_args(as));
        if (!holes.empty()) {
            if (j.column.empty()) return sql_error("XX000", "an SQL/JSON expression's operand is missing");
            LOGOS_TRY(auto hs, Seq<int64_t>::make(doc_, holes.size()));
            for (int64_t h: holes) { LOGOS_TRY_VOID(hs.push_back(h)); }
            LOGOS_TRY_VOID(n.set_holes(hs));
        }
        LOGOS_TRY_VOID(n.set_negated(flag(e.negated())));
        bool any_format = false;
        for (const auto& f: j.formats) any_format = any_format || f.json || !f.encoding.empty();
        if (any_format) {
            LOGOS_TRY(auto fs, formats(j.formats));
            LOGOS_TRY_VOID(n.set_formats(fs));
        }
        LOGOS_TRY(auto f, format(j.format));
        LOGOS_TRY_VOID(n.set_format(f));
        if (j.absent >= 0) { LOGOS_TRY_VOID(n.set_absent(int32_t(j.absent))); }
        if (j.unique >= 0) { LOGOS_TRY_VOID(n.set_unique(int32_t(j.unique))); }
        if (j.returning) {
            LOGOS_TRY(auto t, type(j.ret));
            LOGOS_TRY_VOID(n.set_returning(t));
        }
        LOGOS_TRY(auto rf, format(j.ret_format));
        LOGOS_TRY_VOID(n.set_ret_format(rf));
        if (!j.names.empty()) {
            LOGOS_TRY(auto ns, names(j.names));
            LOGOS_TRY_VOID(n.set_names(ns));
        }
        if (j.wrapper >= 0) { LOGOS_TRY_VOID(n.set_wrapper(int32_t(j.wrapper))); }
        if (j.quotes >= 0) { LOGOS_TRY_VOID(n.set_quotes(int32_t(j.quotes))); }
        LOGOS_TRY(auto oe, behavior(j.on_empty));
        LOGOS_TRY_VOID(n.set_on_empty(oe));
        LOGOS_TRY(auto oerr, behavior(j.on_error));
        LOGOS_TRY_VOID(n.set_on_error(oerr));
        LOGOS_TRY_VOID(n.set_column(text(j.column)));
        return n;
    }

    lw::WritCtr& doc_;
    const Scope& s_;
};

// S19: where a query reads a full join's columns: their bare names are resolved in each query
// from the one that reads up to the join's, so no range of these may have another column of the name.
struct JoinReads {
    uint32_t join;   // its number in the query the walk begins at
    const std::vector<std::string>& cols;
    std::map<const void*, std::vector<std::string>>& out;
    std::vector<const void*> path;   // the queries around, that one first

    void map(l2::Map m)
    {
        const uint64_t code = m.schema_type_code();
        if (code == ir::MergedCol::idl_code) return;   // by its side, not by a name
        if (code == ir::Var::idl_code) {
            const auto n = size_t(l2::num<int32_t>(m, 3, 0));
            if (l2::num<uint32_t>(m, 1, 0) + 1 != path.size() || l2::num<uint32_t>(m, 2, 0) != join || n < 1 || n > cols.size()) return;
            for (const void* q: path) {
                auto& names = out[q];
                if (std::ranges::find(names, cols[n - 1]) == names.end()) names.push_back(cols[n - 1]);
            }
            return;
        }
        if (code == ir::Query::idl_code) path.push_back(m.ptr());
        for (uint8_t k = 0; k < 52; k++) value(m.get(k), m.holder());
        if (code == ir::Query::idl_code) path.pop_back();
    }
    void value(const lw::AnyVal& v, lw::MemHolder* h)
    {
        if (lw::is_ref_of(v, lw::tc::TINYMAP)) map(l2::Map(v, h));
        else if (lw::is_ref_of(v, lw::tc::ARRAY)) {
            const lw::ArrayRef a(v, h);
            for (uint64_t i = 0; i < a.size(); i++) value(a.get(i), h);
        }
    }
};

// S19: the names of a tree's ranges, each with the relation whose own name it is (0: an alias or another's).
struct RangeNames {
    std::function<std::string(uint64_t)> name_of;
    std::vector<std::pair<std::string, uint64_t>> names;

    void range(const lw::Object& o, uint64_t code)
    {
        const auto add = [&](std::optional<std::string_view> alias, std::string_view name) {
            const std::string_view n = alias && !alias->empty() ? *alias : name;
            if (!n.empty()) names.emplace_back(std::string(n), 0);
        };
        switch (code) {
            case ir::RelRange::idl_code:
                if (const auto r = ir::RelRange::view(o); r && r->alias().value_or("").empty()) names.emplace_back(name_of(r->rid()), r->rid());
                else if (r) add(r->alias(), {});
                break;
            case ir::SysRange::idl_code: if (const auto r = ir::SysRange::view(o)) add(r->alias(), r->name()); break;
            case ir::QueryRange::idl_code: if (const auto r = ir::QueryRange::view(o)) add(r->alias(), {}); break;
            case ir::CteRange::idl_code: if (const auto r = ir::CteRange::view(o)) add(r->alias(), r->name()); break;
            case ir::JsonTableRange::idl_code: if (const auto r = ir::JsonTableRange::view(o)) add(r->alias(), "json_table"); break;
            case ir::ProgramRange::idl_code: if (const auto r = ir::ProgramRange::view(o)) add(r->alias(), {}); break;
            case ir::FuncRange::idl_code:
                if (const auto r = ir::FuncRange::view(o)) {
                    const ir::Func f = r->call();
                    std::string_view n = f.name();
                    if (const auto dot = n.rfind('.'); dot != n.npos) n = n.substr(dot + 1);
                    add(r->alias(), n);
                }
                break;
            default: break;
        }
    }
    void value(const lw::AnyVal& v, lw::MemHolder* h)
    {
        if (lw::is_ref_of(v, lw::tc::TINYMAP)) {
            const l2::Map m(v, h);
            range(lw::Object(v, h), m.schema_type_code());
            for (uint8_t k = 0; k < 52; k++) value(m.get(k), m.holder());
        }
        else if (lw::is_ref_of(v, lw::tc::ARRAY)) {
            const lw::ArrayRef a(v, h);
            for (uint64_t i = 0; i < a.size(); i++) value(a.get(i), h);
        }
    }
};

// The reader: a tree into an AST.
class Reader {
public:
    static TypeName type_name(const ir::TypeRef& t, const Catalog* c) { return type(t, c); }
    explicit Reader(const Scope& s): s_(s) {}
    // A policy's: a subquery's range of the policy's table's name gets an alias of its own
    // (t_1, as ruleutils names it), for the subquery to name the table beside it.
    bool apart{};
    // A policy's table's name was needed under a range of it (read again with `apart`).
    bool clashed{};

    // M4 B2c3c: an L2 item of the reader's document where L2 holds the node (its
    // operands the reader's too: the document is the tree's alone), else an AST node.
    Expected<ExprH> expr(const ir::Expr& x)
    {
        if (!x) return sql_error("XX000", "an L3 tree holds a node of no expression's schema");
        ast::Expr ev;
        ast::Expr* const e = &ev;
        LOGOS_TRY_VOID(x.visit(overloaded{
            [&](const ir::Lit& n) -> Expected<void> {
                e->kind = EK::literal;
                e->lit = Lit(n.kind());
                if (auto t = n.text()) e->text = std::string(*t);
                if (auto rid = n.rel()) note(*rid);
                if (auto rid = n.rel(); rid && s_.cat) {
                    // S4b, S8: its name now, with its schema.
                    if (auto x = relation_text(*s_.cat, *rid)) e->text = std::move(*x);
                }
                return {};
            },
            [&](const ir::ColRef& n) -> Expected<void> {
                e->kind = EK::column;
                if (auto side = n.side()) {
                    const std::string row = *side == 2 ? "old" : "new";
                    if (n.attnum() == WholeRow) {
                        e->star = true;
                        e->text = row;
                        return {};
                    }
                    e->qual = row;
                }
                if (s_.domain) {
                    e->text = "value";
                    return {};
                }
                if (n.attnum() == TableOid) {
                    e->text = "tableoid";
                }
                else if (n.attnum() == WholeRow) {   // by the table's name now
                    e->star = true;
                    e->text = s_.table->name;
                }
                else {
                    const int32_t attnum = number(s_.table->oid, n, n.attnum(), &ir::ColRef::set_attnum);
                    if (!n.side() || s_.type_fields) note(s_.table->oid, attnum);
                    const int i = column_at(*s_.table, int16_t(attnum));
                    if (i < 0) return sql_error("XX000", std::format("an L3 tree names attnum {}, a column {} does not have", attnum, s_.table->name));
                    e->text = s_.table->cols[size_t(i)].name;
                }
                if (!levels_.empty() && !n.side()) {
                    // Q4: the policy's table's column inside its subquery: by the table's
                    // name, which no range of the subquery's may take.
                    const std::string& tn = s_.table->name;
                    for (const auto& l: levels_) {
                        for (const auto& r: l.ranges) {
                            if (takes_name(r.qual, tn)) {
                                clashed = true;
                                return sql_error("XX000", std::format("a column of table \"{}\" under a range of its name", tn));
                            }
                        }
                    }
                    if (!e->star) e->qual = tn;
                }
                return {};
            },
            [&](const ir::Unary& n) -> Expected<void> {
                e->kind = EK::unary;
                e->op = std::string(n.op());
                return push(*e, n.arg());
            },
            [&](const ir::Binary& n) -> Expected<void> {
                e->kind = EK::binary;
                e->op = std::string(n.op());
                LOGOS_TRY_VOID(push(*e, n.lhs()));
                return push(*e, n.rhs());
            },
            [&](const ir::Func& n) -> Expected<void> {
                e->kind = EK::func;
                e->op = std::string(n.name());
                if (auto rid = n.fn_rid()) {
                    note(*rid);
                    e->fn_rid = *rid;   // S9: what is bound again calls this one
                }
                if (auto rid = n.fn_rid(); rid && s_.cat) {
                    // S4b, S8: its name now, with its schema (a built-in of its name or another
                    // schema's function does not take it).
                    auto x = levels_.empty() ? function_text(*s_.cat, *rid) : qualified_function(*rid);
                    if (x) e->op = std::move(*x);
                }
                LOGOS_TRY_VOID(push_all(*e, n.args()));
                e->distinct = n.distinct().has_value();
                e->star = n.star().has_value();
                if (auto ns = n.arg_names()) {
                    for (uint64_t i = 0; i < ns->size(); i++) e->arg_names.emplace_back((*ns)[i].text());
                    e->arg_name_pos.assign(e->arg_names.size(), 0);
                    if (auto ps = n.arg_name_pos()) {
                        for (uint64_t i = 0; i < ps->size() && i < e->arg_name_pos.size(); i++) e->arg_name_pos[i] = Pos((*ps)[i]);
                    }
                }
                if (auto v = n.variadic()) e->variadic = *v;
                e->sql_syntax = n.sql_syntax().has_value();
                if (auto w = n.over()) { LOGOS_TRY(e->over, window(*w)); }
                if (auto f = n.filter()) { LOGOS_TRY(e->filter, expr(*f)); }
                if (auto ks = n.agg_order()) { LOGOS_TRY(e->agg_order, sort_keys(*ks)); }
                e->within_group = n.within_group().has_value();
                if (auto q = n.qual()) e->qual = std::string(*q);
                if (auto t = n.text()) {   // B2c4c2: an UPDATE target's call's
                    e->text = std::string(*t);
                    note_field(n.of().value_or(0), *t);
                }
                return {};
            },
            [&](const ir::Case& n) -> Expected<void> {
                e->kind = EK::case_;
                if (auto o = n.operand()) {
                    LOGOS_TRY_VOID(push(*e, *o));
                }
                else {
                    e->args.push_back(nullptr);
                }
                LOGOS_TRY_VOID(push_all(*e, n.whens()));
                if (auto x = n.otherwise()) {
                    LOGOS_TRY(e->else_, expr(*x));
                }
                return {};
            },
            [&](const ir::Cast& n) -> Expected<void> {
                e->kind = EK::cast;
                e->type = type(n.ty(), s_.cat);
                e->op_pos = n.op_pos().value_or(0);
                return push(*e, n.arg());
            },
            [&](const ir::Is& n) -> Expected<void> {
                e->kind = EK::is;
                e->op = std::string(n.what());
                LOGOS_TRY_VOID(push(*e, n.arg()));
                if (auto r = n.rhs()) { LOGOS_TRY_VOID(push(*e, *r)); }
                e->negated = n.negated().has_value();
                return {};
            },
            [&](const ir::Between& n) -> Expected<void> {
                e->kind = EK::between;
                LOGOS_TRY_VOID(push(*e, n.arg()));
                LOGOS_TRY_VOID(push(*e, n.lo()));
                LOGOS_TRY_VOID(push(*e, n.hi()));
                e->negated = n.negated().has_value();
                e->symmetric = n.symmetric().has_value();
                return {};
            },
            [&](const ir::InList& n) -> Expected<void> {
                e->kind = EK::in_list;
                LOGOS_TRY_VOID(push(*e, n.arg()));
                LOGOS_TRY_VOID(push_all(*e, n.items()));
                e->negated = n.negated().has_value();
                return {};
            },
            [&](const ir::Like& n) -> Expected<void> {
                e->kind = EK::like;
                e->op = std::string(n.op());
                LOGOS_TRY_VOID(push(*e, n.arg()));
                LOGOS_TRY_VOID(push(*e, n.pattern()));
                if (auto x = n.escape()) { LOGOS_TRY_VOID(push(*e, *x)); }
                e->negated = n.negated().has_value();
                return {};
            },
            [&](const ir::Row& n) -> Expected<void> {
                e->kind = EK::row;
                e->parens = n.bare().has_value();
                return push_all(*e, n.items());
            },
            [&](const ir::Array& n) -> Expected<void> {
                e->kind = EK::array;
                return push_all(*e, n.items());
            },
            [&](const ir::Subscript& n) -> Expected<void> {
                e->kind = EK::subscript;
                if (n.spec()) e->spec = true;   // B2c4c2: an assignment's, no base
                else if (auto a = n.arg()) {
                    LOGOS_TRY_VOID(push(*e, *a));
                }
                else return sql_error("XX000", "a subscript's base is missing");
                e->star = n.slice().has_value();
                e->parens = n.parens().has_value();
                if (auto lo = n.lo()) {
                    LOGOS_TRY_VOID(push(*e, *lo));
                }
                else {
                    e->args.push_back(nullptr);
                }
                if (auto hi = n.hi()) {
                    LOGOS_TRY_VOID(push(*e, *hi));
                }
                else if (e->star) {
                    e->args.push_back(nullptr);
                }
                return {};
            },
            [&](const ir::AnyArray& n) -> Expected<void> {
                e->kind = EK::any_array;
                e->op = std::string(n.op());
                e->text = n.all() ? "all" : "any";
                LOGOS_TRY_VOID(push(*e, n.lhs()));
                return push(*e, n.rhs());
            },
            [&](const ir::Field& n) -> Expected<void> {
                e->kind = EK::field;
                e->text = std::string(n.name());
                e->star = s_.l2 && n.star().value_or(0) > 0;   // L2's (x).* (an L3 query's targets read theirs before)
                e->of = n.of().value_or(0);
                note_field(e->of, n.name());
                return push(*e, n.arg());
            },
            [&](const ir::Collate& n) -> Expected<void> {
                e->kind = EK::collate;
                e->text = std::string(n.name());
                return push(*e, n.arg());
            },
            [&](const ir::Json& n) -> Expected<void> { return json(*e, n); },
            [&](const ir::Var& n) -> Expected<void> { return var(*e, n); },
            [&](const ir::OutputRef& n) -> Expected<void> {
                if (levels_.empty() || n.n() < 0 || size_t(n.n()) >= levels_.back().outputs.size()) {
                    return sql_error("XX000", std::format("an L3 output column {} is not its query's", n.n()));
                }
                e->kind = EK::column;
                e->text = levels_.back().outputs[size_t(n.n())];
                return {};
            },
            [&](const ir::ArgRef& n) -> Expected<void> {
                ast::Expr p;
                p.kind = EK::param;
                p.param = n.n() + 1;
                if (auto f = n.field()) {
                    e->kind = EK::field;
                    e->text = std::string(*f);
                    e->of = n.of().value_or(0);
                    note_field(e->of, *f);
                    e->args.push_back(w_.finish(std::move(p)));
                    return {};
                }
                *e = std::move(p);
                return {};
            },
            [&](const ir::SubLink& n) -> Expected<void> { return sublink(*e, n); },
            // B1 (docs/sql-binder-writ-design.md): L2's own forms.
            [&](const ir::ColName& n) -> Expected<void> {
                e->kind = EK::column;
                e->qual = std::string(n.qual().value_or(""));
                e->text = std::string(n.name());
                e->star = n.star().has_value();
                return {};
            },
            [&](const ir::ParamRef& n) -> Expected<void> {
                e->kind = EK::param;
                e->param = n.n();
                return {};
            },
            [&](const ir::DefaultExpr&) -> Expected<void> {
                e->kind = EK::default_;
                return {};
            },
        }));
        // B1: an L2 node's position and parentheses (keys 40 and 41 of every expression's
        // item; a stored tree has neither).
        if (s_.l2) {
            const auto m = x.idl_map();
            if (auto p = logos::idl::Wire<std::optional<uint32_t>>::read(m.get(40), m.holder())) e->pos = *p;
            if (!m.get(41).is_null()) e->parens = true;
        }
        return w_.finish(std::move(ev));
    }

    // ---- M3 Q2: a query's tree into an AST, its names as they are in the catalog now.
    Expected<ast::QueryP> query(const ir::Query& n)
    {
        if (!s_.cat && !s_.l2) return sql_error("XX000", "an L3 query is read with a catalog");
        auto q = std::make_shared<ast::Query>();
        q->pos = n.pos().value_or(0);
        if (levels_.empty() && !s_.l2) {
            root_ = n;
            bare_.clear();
            range_names_.reset();
        }
        levels_.emplace_back();
        const size_t ctes_at = ctes_.size();
        struct Pop {
            std::vector<RLevel>& l;
            std::vector<std::pair<std::string, std::vector<std::string>>>& c;
            size_t at;
            ~Pop()
            {
                l.pop_back();
                c.resize(at);
            }
        } pop{levels_, ctes_, ctes_at};
        q->recursive = n.recursive().has_value();
        if (auto cs = n.ctes()) {
            for (uint64_t i = 0; i < cs->size(); i++) {
                const ir::Cte c = (*cs)[i];
                ast::Cte x;
                x.name = std::string(c.name());
                if (auto ns = c.cols()) x.cols = strings(*ns);
                x.pos = c.pos().value_or(0);
                if (c.modifies()) {   // B2c4c: a nested data-modifying one, L2's mark
                    x.modifies = true;
                    q->with.push_back(std::move(x));
                    continue;
                }
                const auto cq = c.query();
                if (!cq) return sql_error("XX000", "a WITH query's query is missing");
                // A recursive query's CTE sees itself.
                std::vector<std::string> cols = x.cols.empty() ? outputs_of(*cq) : x.cols;
                if (q->recursive) ctes_.emplace_back(x.name, cols);
                LOGOS_TRY(x.query, query(*cq));
                if (!q->recursive) ctes_.emplace_back(x.name, std::move(cols));
                q->with.push_back(std::move(x));
            }
        }
        if (auto op = n.setop()) {
            q->op = SetOp(*op);
            q->all = n.all().has_value();
            auto l = n.lhs();
            auto r = n.rhs();
            if (!l || !r) return sql_error("XX000", "an L3 set operation's side is missing");
            levels_.back().outputs = outputs_of(*l);
            LOGOS_TRY(q->left, query(*l));
            LOGOS_TRY(q->right, query(*r));
        }
        else if (auto rows = n.rows()) {
            q->is_values = true;
            for (uint64_t i = 0; i < rows->size(); i++) {
                ast::Expr row;
                LOGOS_TRY_VOID(push_all(row, (*rows)[i].items()));
                q->values.push_back(std::move(row.args));
            }
        }
        else {
            levels_.back().outputs = outputs_of(n);
            if (auto rs = n.ranges()) {
                if (!s_.l2) {
                    uint32_t at = 0;
                    std::vector<std::pair<uint32_t, std::vector<std::string>>> full;
                    for (uint64_t i = 0; i < rs->size(); i++) joined((*rs)[i], {}, at, levels_.back().joined, full);
                    for (const auto& [join, cols]: full) JoinReads{join, cols, bare_, {}}.value(n.idl_map_.to_anyval(), n.idl_map_.holder());
                    if (const auto it = bare_.find(n.idl_map_.ptr()); it != bare_.end()) levels_.back().bare = it->second;
                    levels_.back().writes = n.modify().has_value();
                }
                for (uint64_t i = 0; i < rs->size(); i++) {
                    LOGOS_TRY(auto t, s_.l2 ? l2_range((*rs)[i]) : range((*rs)[i]));
                    q->from.push_back(std::move(t));
                }
            }
            q->distinct = n.distinct().has_value();
            if (auto xs = n.distinct_on()) { LOGOS_TRY(q->distinct_on, exprs(*xs)); }
            if (auto m = n.modify()) { LOGOS_TRY(q->modify, modify(*m)); }
            if (auto ts = n.targets()) {
                for (uint64_t i = 0; i < ts->size(); i++) {
                    const ir::Target t = (*ts)[i];
                    const auto target = t.expr();   // get_if points into it
                    if (auto f = target.get_if<ir::Field>(); f && f->star().value_or(0) > 0 && whole_star(*ts, i, *f->star())) {
                        // (x).*: its fields' targets one item again, x bound once.
                        ast::SelectItem it;
                        ast::Expr x;
                        x.kind = EK::field;
                        x.star = true;
                        LOGOS_TRY_VOID(push(x, f->arg()));
                        it.expr = w_.finish(std::move(x));
                        q->items.push_back(std::move(it));
                        for (uint64_t k = 0; k < *f->star(); k++) note_field(f->of().value_or(0), (*ts)[i + k].name());
                        i += *f->star() - 1;
                        continue;
                    }
                    ast::SelectItem it;
                    LOGOS_TRY(it.expr, expr(t.expr()));
                    it.alias = std::string(t.name());
                    q->items.push_back(std::move(it));
                }
            }
            if (auto is = n.items()) {
                for (uint64_t i = 0; i < is->size(); i++) {
                    const ir::Item x = (*is)[i];
                    ast::SelectItem it;
                    if (auto e = x.expr()) { LOGOS_TRY(it.expr, expr(*e)); }
                    it.alias = std::string(x.alias().value_or(""));
                    it.star = x.star().has_value();
                    it.star_qual = std::string(x.star_qual().value_or(""));
                    it.pos = x.pos().value_or(0);
                    q->items.push_back(std::move(it));
                }
            }
            if (auto x = n.cond()) { LOGOS_TRY(q->where, expr(*x)); }
            if (auto xs = n.group_by()) { LOGOS_TRY(q->group, exprs(*xs)); }
            if (auto gs = n.grouping_sets()) {
                for (uint64_t i = 0; i < gs->size(); i++) {
                    const auto is = (*gs)[i].items();
                    std::vector<int> set;
                    for (uint64_t j = 0; j < is.size(); j++) set.push_back(is[j].n());
                    q->grouping_sets.push_back(std::move(set));
                }
            }
            if (auto x = n.having()) { LOGOS_TRY(q->having, expr(*x)); }
            if (auto ws = n.windows()) {
                for (uint64_t i = 0; i < ws->size(); i++) {
                    const ir::WindowDef w = (*ws)[i];
                    LOGOS_TRY(auto d, window(w));
                    q->windows.emplace_back(std::string(w.name().value_or("")), std::move(d));
                }
            }
        }
        if (auto ks = n.order_by()) { LOGOS_TRY(q->order, sort_keys(*ks)); }
        if (auto x = n.limit()) { LOGOS_TRY(q->limit, expr(*x)); }
        if (auto x = n.offset()) { LOGOS_TRY(q->offset, expr(*x)); }
        q->with_ties = n.with_ties().has_value();
        if (auto ls = n.locks()) {
            for (uint64_t i = 0; i < ls->size(); i++) {
                const ir::RowLock l = (*ls)[i];
                auto& x = q->locks.emplace_back(l.strength(), l.wait().value_or(0));
                if (auto of = l.of()) {
                    for (uint64_t k = 0; k < of->size(); k++) {
                        const ir::ColName c = (*of)[k];
                        x.of.emplace_back(std::string(c.qual().value_or("")), std::string(c.name()), Pos(c.pos().value_or(0)));
                    }
                }
                if (const auto at = l.range()) {   // S20: a stored one's
                    uint32_t k = 0;
                    const ast::TableRef* t = nullptr;
                    for (const auto& f: q->from) {
                        if (!t) t = range_at(*f, *at, k);
                    }
                    if (!t) return sql_error("XX000", std::format("an L3 query locks range {}, which it does not have", *at));
                    if (t->alias.empty()) x.of.emplace_back(t->schema, t->name);
                    else x.of.emplace_back(std::string(), t->alias);
                }
            }
        }
        else if (n.locking()) {   // a tree of before S20: every range's
            q->locks.emplace_back(uint8_t(4));
        }
        q->is_return = n.is_return().has_value();
        return q;
    }

private:
    // The range of a number, of a FROM item's in preorder from `k`.
    static const ast::TableRef* range_at(const ast::TableRef& t, uint32_t at, uint32_t& k)
    {
        if (k++ == at) return &t;
        if (t.kind != ast::TableRef::K::join) return nullptr;
        const auto* l = range_at(*t.left, at, k);
        return l ? l : range_at(*t.right, at, k);
    }

    // S9c (Q13): what a query that writes does, its ranges read.
    Expected<std::shared_ptr<ast::Modify>> modify(const ir::Modify& n)
    {
        auto m = std::make_shared<ast::Modify>();
        m->command = char(n.command());
        m->overriding = char(n.overriding().value_or(0));
        if (auto xs = n.sets()) { LOGOS_TRY(m->sets, assigns(*xs)); }
        if (auto src = n.source()) { LOGOS_TRY(m->source, query(*src)); }
        m->conflict = char(n.conflict().value_or(0));
        if (auto ks = n.keys()) { LOGOS_TRY(m->keys, exprs(*ks)); }
        if (auto x = n.keys_cond()) { LOGOS_TRY(m->keys_cond, expr(*x)); }
        m->constraint = std::string(n.constraint().value_or(""));
        if (auto* k = s_.constraint; k && m->constraint == k->name && !levels_.back().ranges.empty()) {
            const Table* t = levels_.back().ranges[0].table;
            if (t && t->oid == k->rel) {
                k->found = true;
                if (!k->now.empty()) k->set.push_back([node = n, now = k->now]() mutable { return node.set_constraint(std::string_view(now)); });
            }
        }
        if (auto xs = n.conflict_sets()) { LOGOS_TRY(m->conflict_sets, assigns(*xs)); }
        if (auto x = n.conflict_cond()) { LOGOS_TRY(m->conflict_cond, expr(*x)); }
        if (auto ws = n.whens()) {
            for (uint64_t i = 0; i < ws->size(); i++) {
                const ir::ModifyWhen w = (*ws)[i];
                ast::ModifyWhen x;
                x.match = char(w.matched());
                if (auto c = w.cond()) { LOGOS_TRY(x.cond, expr(*c)); }
                x.action = char(w.action());
                if (auto xs = w.sets()) { LOGOS_TRY(x.sets, assigns(*xs)); }
                x.overriding = char(w.overriding().value_or(0));
                m->whens.push_back(std::move(x));
            }
        }
        return m;
    }

    // Columns assigned: the target's (the level's first range), by their numbers.
    Expected<std::vector<ast::Assign>> assigns(const Seq<ir::Assign>& xs)
    {
        std::vector<ast::Assign> r;
        for (uint64_t i = 0; i < xs.size(); i++) {
            const ir::Assign n = xs[i];
            ast::Assign a;
            a.attnum = n.attnum();
            if (s_.l2) a.name = std::string(n.name().value_or(""));
            else {
                if (levels_.back().ranges.empty()) return sql_error("XX000", "an L3 assignment has no target");
                const RRange& t = levels_.back().ranges[0];
                if (t.table) {
                    a.attnum = number(t.table->oid, n, a.attnum, &ir::Assign::set_attnum);
                    note(t.table->oid, a.attnum);
                    const int c = column_at(*t.table, int16_t(a.attnum));
                    if (c < 0) {
                        return sql_error("XX000", std::format("an L3 tree assigns attnum {}, a column {} does not have", a.attnum, t.table->name));
                    }
                    a.name = t.table->cols[size_t(c)].name;
                }
                else {
                    if (a.attnum < 1 || size_t(a.attnum) > t.cols.size()) {
                        return sql_error("XX000", std::format("an L3 assignment's number {} is not its target's", a.attnum));
                    }
                    a.name = t.cols[size_t(a.attnum - 1)];
                }
            }
            if (auto v = n.value()) { LOGOS_TRY(a.value, expr(*v)); }
            if (auto fs = n.fields()) {
                a.fields = strings(*fs);
                for (uint64_t i = 0; i < fs->size(); i++) note_field((*fs)[i].of().value_or(0), (*fs)[i].text());
            }
            if (auto ss = n.subs()) { LOGOS_TRY(a.subs, exprs(*ss)); }
            r.push_back(std::move(a));
        }
        return r;
    }

    // A level's ranges, numbered as the writer numbered them: what names a column of each.
    struct RRange {
        std::string qual;                // its alias, else its name (empty: none)
        const Table* table{};            // a table's: its columns by attnum
        std::vector<std::string> cols;   // another's (a table's: its column aliases)
        std::vector<std::pair<uint64_t, std::string>> fields;   // S11: a function's: the type's field each is
    };
    // S19: what the joins above a range name of it: columns of its own, by the names they have
    // in USING, and all the names of those joins, which no other column of it may have.
    struct Joined {
        std::vector<std::pair<ir::Var, std::string>> columns;
        std::vector<std::string> names;
    };
    struct RLevel {
        std::vector<RRange> ranges;
        std::vector<std::string> outputs;
        std::map<uint32_t, Joined> joined{};   // by the range's number
        std::vector<std::string> bare{};       // S19: names no column of its ranges but a join's may have
        bool writes{};                         // its first range is a statement's target
    };
    std::vector<RLevel> levels_;
    std::vector<std::pair<std::string, std::vector<std::string>>> ctes_;   // the CTEs in scope, by name
    std::optional<ir::Query> root_;   // the query of no other being read
    std::map<const void*, std::vector<std::string>> bare_;   // S19: a query's (by its item): the full joins' columns read in it
    std::optional<std::vector<std::pair<std::string, uint64_t>>> range_names_;   // S19: root_'s (RangeNames)

    static std::vector<std::string> strings(const Seq<ir::Name>& ns)
    {
        std::vector<std::string> r;
        for (uint64_t i = 0; i < ns.size(); i++) r.emplace_back(ns[i].text());
        return r;
    }

    // A query's output names: its targets', its set operation's left side's, VALUES's.
    static std::vector<std::string> outputs_of(const ir::Query& n)
    {
        if (auto ts = n.targets()) {
            std::vector<std::string> r;
            for (uint64_t i = 0; i < ts->size(); i++) r.emplace_back((*ts)[i].name());
            return r;
        }
        if (auto l = n.lhs()) return outputs_of(*l);
        if (auto rows = n.rows(); rows && rows->size()) {
            std::vector<std::string> r;
            for (uint64_t i = 0; i < (*rows)[0].items().size(); i++) r.push_back(std::format("column{}", i + 1));
            return r;
        }
        return {};
    }

    Expected<std::vector<ExprH>> exprs(const Seq<ir::Expr>& xs)
    {
        std::vector<ExprH> r;
        for (uint64_t i = 0; i < xs.size(); i++) {
            LOGOS_TRY(auto x, expr(xs[i]));
            r.push_back(std::move(x));
        }
        return r;
    }

    Expected<std::vector<OrderItem>> sort_keys(const Seq<ir::SortKey>& ks)
    {
        std::vector<OrderItem> r;
        for (uint64_t i = 0; i < ks.size(); i++) {
            const ir::SortKey k = ks[i];
            OrderItem o;
            LOGOS_TRY(o.expr, expr(k.expr()));
            o.desc = k.desc().has_value();
            o.nulls = k.nulls().value_or(0);
            r.push_back(std::move(o));
        }
        return r;
    }

    Expected<std::shared_ptr<WindowDef>> window(const ir::WindowDef& w)
    {
        auto d = std::make_shared<WindowDef>();
        d->ref = std::string(w.base().value_or(""));
        if (auto xs = w.partition()) { LOGOS_TRY(d->partition, exprs(*xs)); }
        if (auto ks = w.order_by()) { LOGOS_TRY(d->order, sort_keys(*ks)); }
        if (auto m = w.mode()) {
            d->mode = FrameMode(*m);
            auto bound = [&](const std::optional<ir::FrameBound>& b, FrameBound& out) -> Expected<void> {
                if (!b) return {};
                out.kind = BoundKind(b->kind());
                out.pos = b->pos().value_or(0);
                if (auto o = b->offset()) { LOGOS_TRY(out.n, expr(*o)); }
                return {};
            };
            LOGOS_TRY_VOID(bound(w.start(), d->start));
            LOGOS_TRY_VOID(bound(w.end(), d->end));
        }
        d->exclude = char(w.exclude().value_or(0));
        d->between = w.between().has_value();
        d->bare = w.bare().has_value();
        d->pos = w.pos().value_or(0);
        return d;
    }

    // A relation of the catalog by its RID: its schema's name and its name; a table's
    // definition, another's columns.
    struct RelOf {
        std::string schema, name;
        const Table* table{};
        bool temp{};
    };
    // A function's name for a query's AST: with its schema (pg_temp a temporary one's).
    std::optional<std::string> qualified_function(uint64_t rid) const
    {
        auto it = s_.cat->functions.find(rid);
        if (it == s_.cat->functions.end()) return std::nullopt;
        const auto& f = *it->second;
        return (temp_id(rid) || temp_id(f.schema) ? std::string("pg_temp") : schema_name_of(*s_.cat, f.schema)) + "." + f.name;
    }

    std::optional<RelOf> rel_of(uint64_t rid) const
    {
        const Catalog& c = *s_.cat;
        auto make = [&](uint64_t schema, const std::string& name, const Table* t) {
            return RelOf{schema_name_of(c, schema), name, t, temp_id(rid) || temp_id(schema)};
        };
        for (const auto& [k, t]: c.tables) {
            if (t->oid == rid) return make(t->schema, t->name, t.get());
        }
        for (const auto& [k, v]: c.views) {
            if (v.oid == rid) return make(v.schema, v.name, nullptr);
        }
        for (const auto& [k, q]: c.sequences) {
            if (q->oid == rid) return make(q->schema, q->name, nullptr);
        }
        return std::nullopt;
    }

    // JSON_TABLE (Q8c), its columns' names (a level's own, then its NESTED PATHs': the
    // binder's order) appended to `out`.
    Expected<std::shared_ptr<JsonTable>> json_table(const ir::JsonTableRange& n, std::vector<std::string>& out)
    {
        auto jt = std::make_shared<JsonTable>();
        LOGOS_TRY(jt->context, expr(n.context()));
        jt->format = format(n.format());
        LOGOS_TRY(jt->path, expr(n.path()));
        jt->path_name = std::string(n.path_name().value_or(""));
        if (auto ns = n.names()) jt->names = strings(*ns);
        if (auto ps = n.passing()) { LOGOS_TRY(jt->passing, exprs(*ps)); }
        if (auto fs = n.formats()) {
            for (uint64_t i = 0; i < fs->size(); i++) jt->formats.push_back(format((*fs)[i]));
        }
        jt->on_error = behavior(n.on_error());
        LOGOS_TRY(jt->cols, json_table_cols(n.cols(), out));
        return jt;
    }

    Expected<std::vector<JsonTableCol>> json_table_cols(const Seq<ir::JsonTableCol>& cs, std::vector<std::string>& out)
    {
        std::vector<JsonTableCol> r;
        for (uint64_t i = 0; i < cs.size(); i++) {
            const ir::JsonTableCol c = cs[i];
            JsonTableCol x;
            x.kind = JsonTableCol::K(c.kind());
            x.name = std::string(c.name().value_or(""));
            x.path = std::string(c.path().value_or(""));
            if (auto f = c.func()) {
                auto e = std::make_shared<ast::Expr>();
                LOGOS_TRY_VOID(json(*e, *f));
                x.fn = std::move(e);
            }
            if (x.kind != JsonTableCol::K::nested) out.push_back(x.name);
            r.push_back(std::move(x));
        }
        for (uint64_t i = 0; i < cs.size(); i++) {
            const ir::JsonTableCol c = cs[i];
            if (auto sub = c.cols()) { LOGOS_TRY(r[size_t(i)].cols, json_table_cols(*sub, out)); }
        }
        return r;
    }

    // S19: the ranges under joins of USING columns, numbered as `range` numbers them.
    // `full`: the full joins, their columns' names.
    static void joined(const ir::Range& x, const std::vector<std::string>& names, uint32_t& at, std::map<uint32_t, Joined>& out,
                       std::vector<std::pair<uint32_t, std::vector<std::string>>>& full)
    {
        const uint32_t me = at++;
        if (!names.empty()) out[me].names = names;
        const auto* const j = x ? x.get_if<ir::JoinRange>() : nullptr;
        if (!j) return;
        std::vector<std::string> under = names;
        if (const auto ms = j->merged()) {
            for (uint64_t i = 0; i < ms->size(); i++) {
                const ir::MergedCol m = (*ms)[i];
                under.emplace_back(m.name());
                for (const ir::Var& v: {m.lhs(), m.rhs()}) out[v.range()].columns.emplace_back(v, m.name());
            }
        }
        if (const auto cols = j->cols(); JoinKind(j->kind()) == JoinKind::full && cols && cols->size()) full.emplace_back(me, strings(*cols));
        joined(j->lhs(), under, at, out, full);
        joined(j->rhs(), under, at, out, full);
    }

    // A name of no column in `cols` and of no join in `names`.
    static std::string name_apart(const std::string& name, const std::vector<std::string>& cols, const std::vector<std::string>& names)
    {
        auto taken = [&](const std::string& n) { return std::ranges::find(cols, n) != cols.end() || std::ranges::find(names, n) != names.end(); };
        for (int i = 1;; i++) {
            std::string n = std::format("{}_{}", name, i);
            if (!taken(n)) return n;
        }
    }

    // S19: a relation's columns, `cols` their names now, as the joins above it name them, the
    // first `aliased` as the query does: true where a name is another than it was, which column
    // aliases say then. `at`: a column's place.
    template <typename Place>
    static Expected<bool> as_joined(const Joined& j, std::vector<std::string>& cols, size_t aliased, Place at)
    {
        std::vector<uint8_t> named(cols.size(), 0);
        std::fill_n(named.begin(), std::min(aliased, cols.size()), uint8_t(1));
        const std::vector<std::string> aliases(cols.begin(), cols.begin() + ptrdiff_t(std::min(aliased, cols.size())));
        bool changed = false;
        for (const auto& [v, name]: j.columns) {
            LOGOS_TRY(const size_t i, at(v));
            if (i >= cols.size()) return sql_error("XX000", std::format("an L3 join's column \"{}\" is not one of its range's", name));
            named[i] = 1;
            changed |= cols[i] != name;
            cols[i] = name;
        }
        for (size_t i = 0; i < cols.size(); i++) {
            if (named[i] || (std::ranges::find(j.names, cols[i]) == j.names.end() && std::ranges::find(aliases, cols[i]) == aliases.end())) continue;
            cols[i] = name_apart(cols[i], cols, j.names);
            changed = true;
        }
        return changed;
    }

    // S19: an alias of relation `rid`, its name where no other range of the query has it.
    std::string range_alias(uint64_t rid, const std::string& name)
    {
        if (!range_names_) {
            RangeNames all{[&](uint64_t r) {
                const auto x = rel_of(r);
                return x ? x->name : std::string();
            }, {}};
            if (root_) all.value(root_->idl_map_.to_anyval(), root_->idl_map_.holder());
            if (s_.table) all.names.emplace_back(s_.table->name, s_.table->oid);
            range_names_ = std::move(all.names);
        }
        std::string r = name;
        for (int i = 1; std::ranges::any_of(*range_names_, [&](const auto& x) { return x.first == r && x.second != rid; }); i++) {
            r = std::format("{}_{}", name, i);
        }
        range_names_->emplace_back(r, rid);
        return r;
    }

    // A view's columns now: those of its list, the others its query's.
    std::vector<std::string> view_columns(uint64_t rid) const
    {
        for (const auto& [k, v]: s_.cat->views) {
            if (v.oid != rid) continue;
            const auto q = v.def ? ir::Query::view(v.def->root_object()) : std::nullopt;
            auto r = q ? outputs_of(*q) : std::vector<std::string>();
            for (size_t i = 0; i < v.cols.size(); i++) {
                if (i < r.size()) r[i] = v.cols[i];
                else r.push_back(v.cols[i]);
            }
            return r;
        }
        return {};
    }

    Expected<ast::TableRefP> range(const ir::Range& x)
    {
        if (!x) return sql_error("XX000", "an L3 tree holds a range of no range's schema");
        auto t = std::make_shared<ast::TableRef>();
        const size_t idx = levels_.back().ranges.size();
        levels_.back().ranges.emplace_back();
        RRange rr;
        std::optional<Joined> above;
        if (const RLevel& lv = levels_.back(); !lv.joined.empty() || !lv.bare.empty()) [[unlikely]] {
            if (const auto it = lv.joined.find(uint32_t(idx)); it != lv.joined.end()) above = it->second;
            if (!lv.bare.empty() && !(lv.writes && idx == 0)) {
                if (!above) above.emplace();
                above->names.insert(above->names.end(), lv.bare.begin(), lv.bare.end());
            }
        }
        auto aliases = [&](const auto& n) {
            t->alias = std::string(n.alias().value_or(""));
            if (auto ns = n.col_aliases()) t->col_aliases = strings(*ns);
        };
        // Its columns' names: the binder's, the column aliases over them.
        auto named = [&](std::vector<std::string> cols) {
            for (size_t i = 0; i < t->col_aliases.size() && i < cols.size(); i++) cols[i] = t->col_aliases[i];
            return cols;
        };
        LOGOS_TRY_VOID(x.visit(overloaded{
            [&](const ir::RelRange& n) -> Expected<void> {
                note(n.rid());
                auto r = rel_of(n.rid());
                if (!r) return sql_error("XX000", std::format("an L3 query names relation {}, which the catalog does not have", n.rid()));
                t->kind = ast::TableRef::K::table;
                t->name = r->name;
                t->schema = r->temp ? "pg_temp" : r->schema;   // qualified: another of its name does not take it
                aliases(n);
                t->only = n.only().has_value();
                rr.qual = !t->alias.empty() ? t->alias : r->temp || t->schema.empty() ? t->name : t->schema + "." + t->name;
                rr.table = r->table;
                rr.cols = r->table ? t->col_aliases : named(n.cols() ? strings(*n.cols()) : std::vector<std::string>{});
                if (!above && t->col_aliases.empty()) return {};
                std::vector<std::string> cols;
                if (r->table) {
                    for (const auto& c: r->table->cols) cols.push_back(c.name);
                    cols = named(std::move(cols));
                }
                else {
                    cols = rr.cols;
                    const auto now = view_columns(n.rid());   // more: OR REPLACE's
                    for (size_t i = cols.size(); i < now.size(); i++) cols.push_back(now[i]);
                }
                LOGOS_TRY(const bool changed, as_joined(above.value_or(Joined{}), cols, t->col_aliases.size(), [&](const ir::Var& v) -> Expected<size_t> {
                    if (!r->table) return size_t(v.attno() - 1);
                    const int32_t attnum = number(n.rid(), v, v.attno(), &ir::Var::set_attno);
                    note(n.rid(), attnum);
                    return size_t(column_at(*r->table, int16_t(attnum)));
                }));
                if (!changed) return {};
                t->col_aliases = rr.cols = std::move(cols);
                if (t->alias.empty()) rr.qual = t->alias = range_alias(n.rid(), r->name);
                return {};
            },
            [&](const ir::SysRange& n) -> Expected<void> {
                t->kind = ast::TableRef::K::table;
                t->schema = std::string(n.schema_name().value_or(""));
                t->name = std::string(n.name());
                aliases(n);
                rr.qual = !t->alias.empty() ? t->alias : t->name;
                rr.cols = named(strings(n.cols()));
                return {};
            },
            [&](const ir::QueryRange& n) -> Expected<void> {
                t->kind = ast::TableRef::K::subquery;
                t->lateral = n.lateral().has_value();
                aliases(n);
                LOGOS_TRY(t->query, query(n.query()));
                rr.qual = t->alias == "*subquery*" ? std::string() : t->alias;
                rr.cols = named(n.cols() ? strings(*n.cols()) : outputs_of(n.query()));
                return {};
            },
            [&](const ir::JoinRange& n) -> Expected<void> {
                t->kind = ast::TableRef::K::join;
                t->join = JoinKind(n.kind());
                LOGOS_TRY(t->left, range(n.lhs()));
                LOGOS_TRY(t->right, range(n.rhs()));
                if (auto on = n.on()) { LOGOS_TRY(t->on, expr(*on)); }
                if (auto ms = n.merged()) {
                    for (uint64_t i = 0; i < ms->size(); i++) t->using_cols.emplace_back((*ms)[i].name());
                }
                aliases(n);
                rr.qual = t->alias;
                rr.cols = named(n.cols() ? strings(*n.cols()) : std::vector<std::string>{});
                return {};
            },
            [&](const ir::FuncRange& n) -> Expected<void> {
                t->kind = ast::TableRef::K::function;
                const ir::Func f = n.call();
                std::string name(f.name());
                if (auto rid = f.fn_rid()) {
                    note(*rid);
                    t->fn_rid = *rid;   // S9
                    if (auto x = qualified_function(*rid)) name = std::move(*x);   // its name now
                }
                if (const auto dot = name.rfind('.'); dot != std::string::npos) {
                    t->schema = name.substr(0, dot);
                    t->name = name.substr(dot + 1);
                }
                else {
                    t->name = name;
                }
                ast::Expr call;
                LOGOS_TRY_VOID(push_all(call, f.args()));
                t->args = std::move(call.args);
                if (auto ns = f.arg_names()) {
                    t->arg_names = strings(*ns);
                    t->arg_name_pos.assign(t->arg_names.size(), 0);
                }
                if (auto v = f.variadic()) t->variadic = *v;
                aliases(n);
                if (auto ds = n.col_defs()) {
                    t->has_col_defs = true;
                    for (uint64_t i = 0; i < ds->size(); i++) {
                        const ir::ColDefName d = (*ds)[i];
                        t->col_defs.push_back(ast::TableRef::ColDef{std::string(d.name()), type(d.ty(), s_.cat)});
                    }
                }
                t->ordinality = n.ordinality().has_value();
                rr.qual = !t->alias.empty() ? t->alias : t->name;
                rr.cols = named(strings(n.cols()));
                if (const auto cs = n.cols(); cs.size() && cs[0].of()) {
                    for (uint64_t i = 0; i < cs.size(); i++) rr.fields.emplace_back(cs[i].of().value_or(0), std::string(cs[i].text()));
                    given_now(*t, rr.cols, rr.fields, above ? above->names : std::vector<std::string>());
                    for (size_t i = 0; above && i < above->columns.size(); i++) {   // S11
                        const size_t c = size_t(above->columns[i].first.attno() - 1);
                        if (c < rr.fields.size()) note_field(rr.fields[c].first, rr.fields[c].second);
                    }
                }
                return {};
            },
            [&](const ir::ProgramRange& n) -> Expected<void> {
                LOGOS_TRY_VOID(program(*t, n));
                aliases(n);
                rr.qual = t->alias;
                rr.cols = named(t->program->cols);
                return {};
            },
            [&](const ir::RelName&) -> Expected<void> { return sql_error("XX000", "an L3 query holds an L2 range"); },
            [&](const ir::JsonTableRange& n) -> Expected<void> {
                t->kind = ast::TableRef::K::function;
                t->name = "json_table";
                aliases(n);
                std::vector<std::string> cols;
                LOGOS_TRY(t->jtable, json_table(n, cols));
                rr.qual = t->alias.empty() ? t->name : t->alias;
                rr.cols = named(std::move(cols));
                return {};
            },
            [&](const ir::CteRange& n) -> Expected<void> {
                t->kind = ast::TableRef::K::table;
                t->name = std::string(n.name());
                aliases(n);
                rr.qual = !t->alias.empty() ? t->alias : t->name;
                rr.cols = named(n.cols() ? strings(*n.cols()) : std::vector<std::string>{});
                return {};
            },
        }));
        if (apart && s_.table && takes_name(rr.qual, s_.table->name)) {
            auto used = [&](const std::string& n) {
                return std::ranges::any_of(levels_, [&](const RLevel& l) {
                    return std::ranges::any_of(l.ranges, [&](const RRange& o) { return o.qual == n; });
                });
            };
            for (int i = 1; t->alias.empty() || takes_name(t->alias, s_.table->name) || used(t->alias); i++) t->alias = std::format("{}_{}", s_.table->name, i);
            rr.qual = t->alias;
        }
        levels_.back().ranges[idx] = std::move(rr);
        return t;
    }
    // A range named `qual` (its alias, or its name, qualified) is what `name` names.
    static bool takes_name(const std::string& qual, const std::string& name)
    {
        return qual == name || (qual.size() > name.size() && qual.ends_with("." + name));
    }

    // V-a: a Datalog program: its text, its .tables' queries.
    Expected<void> program(ast::TableRef& t, const ir::ProgramRange& n)
    {
        t.kind = ast::TableRef::K::program;
        auto p = std::make_shared<ast::Program>();
        p->text = std::string(n.text());
        p->cols = strings(n.cols());
        p->kinds = std::string(n.kinds());
        p->text_at = n.text_at().value_or(0);
        p->quote = n.quote().value_or(0);
        for (uint64_t i = 0; i < n.inputs().size(); i++) {
            const ir::ProgramInput in = n.inputs()[i];
            LOGOS_TRY(auto q, query(in.query()));
            p->inputs.push_back({std::move(q), std::string(in.words())});
        }
        t.program = std::move(p);
        return {};
    }

    // M4 B3b: an L2 range: a relation and a function by their names as written.
    Expected<ast::TableRefP> l2_range(const ir::Range& x)
    {
        if (!x) return sql_error("XX000", "an L2 tree holds a range of no range's schema");
        auto t = std::make_shared<ast::TableRef>();
        auto aliases = [&](const auto& n) {
            t->alias = std::string(n.alias().value_or(""));
            if (auto ns = n.col_aliases()) t->col_aliases = strings(*ns);
            t->pos = n.pos().value_or(0);
        };
        LOGOS_TRY_VOID(x.visit(overloaded{
            [&](const ir::RelName& n) -> Expected<void> {
                t->kind = ast::TableRef::K::table;
                t->schema = std::string(n.schema_name().value_or(""));
                t->name = std::string(n.name());
                aliases(n);
                t->only = n.only().has_value();
                t->name_end = n.name_end().value_or(0);
                return {};
            },
            [&](const ir::QueryRange& n) -> Expected<void> {
                t->kind = ast::TableRef::K::subquery;
                t->lateral = n.lateral().has_value();
                aliases(n);
                t->schema = std::string(n.schema_name().value_or(""));
                LOGOS_TRY(t->query, query(n.query()));
                return {};
            },
            [&](const ir::JoinRange& n) -> Expected<void> {
                t->kind = ast::TableRef::K::join;
                t->join = JoinKind(n.kind());
                LOGOS_TRY(t->left, l2_range(n.lhs()));
                LOGOS_TRY(t->right, l2_range(n.rhs()));
                if (auto on = n.on()) { LOGOS_TRY(t->on, expr(*on)); }
                if (auto us = n.using_cols()) t->using_cols = strings(*us);
                t->natural = n.natural().has_value();
                aliases(n);
                return {};
            },
            [&](const ir::FuncRange& n) -> Expected<void> {
                t->kind = ast::TableRef::K::function;
                const ir::Func f = n.call();
                t->name = std::string(f.name());
                t->schema = std::string(n.schema_name().value_or(""));
                ast::Expr call;
                LOGOS_TRY_VOID(push_all(call, f.args()));
                t->args = std::move(call.args);
                if (auto ns = f.arg_names()) {
                    t->arg_names = strings(*ns);
                    t->arg_name_pos.assign(t->arg_names.size(), 0);
                    if (auto ps = f.arg_name_pos()) {
                        for (uint64_t i = 0; i < ps->size() && i < t->arg_name_pos.size(); i++) t->arg_name_pos[i] = Pos((*ps)[i]);
                    }
                }
                if (auto v = f.variadic()) t->variadic = *v;
                aliases(n);
                if (auto ds = n.col_defs()) {
                    t->has_col_defs = true;
                    for (uint64_t i = 0; i < ds->size(); i++) {
                        const ir::ColDefName d = (*ds)[i];
                        t->col_defs.push_back(ast::TableRef::ColDef{std::string(d.name()), type(d.ty(), nullptr)});
                    }
                }
                t->ordinality = n.ordinality().has_value();
                t->lateral = n.lateral().has_value();
                t->name_end = n.name_end().value_or(0);
                t->col_defs_pos = n.col_defs_pos().value_or(0);
                return {};
            },
            [&](const ir::JsonTableRange& n) -> Expected<void> {
                // B3d4: JSON_TABLE, its expressions the items of the document read (its
                // reader's caller keeps it: the laws').
                t->kind = ast::TableRef::K::function;
                t->name = "json_table";
                aliases(n);
                t->jtable = RangeRef::of_l2(n.idl_map_.borrow()).jtable();
                return {};
            },
            [&](const ir::ProgramRange& n) -> Expected<void> {
                LOGOS_TRY_VOID(program(*t, n));
                aliases(n);
                return {};
            },
            [&](const auto&) -> Expected<void> { return sql_error("XX000", "an L2 query holds an L3 range"); },
        }));
        return t;
    }

    // S10: whether the `n` targets from `i`, the fields of a (x).*, are those its type has now,
    // each a target of the field's name.
    bool whole_star(const Seq<ir::Target>& ts, uint64_t i, uint64_t n) const
    {
        std::optional<std::vector<std::string>> now;
        for (uint64_t k = 0; k < n; k++) {
            if (i + k >= ts.size()) return false;
            const ir::Target t = ts[i + k];
            const auto x = t.expr();   // get_if points into it
            const auto f = x.get_if<ir::Field>();
            if (!f || f->name() != t.name()) return false;
            if (k == 0 && s_.cat && f->of()) {
                now = field_names(*s_.cat, *f->of());
                if (now && now->size() != n) return false;
            }
            if (now && (*now)[k] != f->name()) return false;
        }
        return true;
    }

    // S11: a function's columns in FROM as it gives them now: a type's fields in its order, each under the query's
    // name for it (`cols`, by `fields`), one the type has got since under a name that neither
    // the query nor a join above it (S19) has.
    void given_now(ast::TableRef& t, const std::vector<std::string>& cols, const std::vector<std::pair<uint64_t, std::string>>& fields,
                   const std::vector<std::string>& joins) const
    {
        const auto now = s_.cat ? field_names(*s_.cat, fields[0].first) : std::nullopt;
        if (!now) return;
        std::vector<std::string> r;
        auto taken = [&](const std::string& n) {
            return std::ranges::find(cols, n) != cols.end() || std::ranges::find(r, n) != r.end() || std::ranges::find(joins, n) != joins.end();
        };
        for (const auto& f: *now) {
            size_t i = 0;
            while (i < fields.size() && !(fields[i].first && fields[i].second == f)) i++;
            std::string n = i < fields.size() ? cols[i] : f;
            if (i == fields.size()) {
                for (int k = 1; taken(n); k++) n = std::format("{}_{}", f, k);
            }
            r.push_back(std::move(n));
        }
        for (size_t i = 0; i < fields.size(); i++) {
            if (!fields[i].first) r.push_back(cols[i]);   // WITH ORDINALITY's
        }
        t.col_aliases = std::move(r);
    }

    // S10: a field of a table's row type is a reference to its column; S11: a composite type's to it by its place.
    void note_field(uint64_t of, std::string_view name) const
    {
        if (!s_.refs || !s_.cat || !of) return;
        for (const auto& [k, u]: s_.cat->types) {
            if (u->oid != of) continue;
            const auto at = std::ranges::find(u->attrs, name, &RecordField::name);
            if (s_.type_fields && at != u->attrs.end()) note(of, int32_t(at - u->attrs.begin()) + 1);
            return;
        }
        for (const auto& [k, t]: s_.cat->tables) {
            if (t->oid != of) continue;
            const int i = t->find(name);
            note(of, i < 0 ? 0 : attnum_of(*t, size_t(i)));
        }
    }

    // M3 Q6: an object read, recorded in the scope's sink.
    void note(uint64_t rid, int32_t attnum = 0) const
    {
        if (s_.refs) s_.refs->push_back(Ref{rid, attnum});
    }

    // The number of a table's column now, which the tree is to have.
    template <typename Node>
    int32_t number(uint64_t rid, const Node& n, int32_t attnum, Expected<void> (Node::*set)(const int32_t&) noexcept) const
    {
        if (!s_.renumbering) [[likely]] return attnum;
        const int32_t now = s_.renumbering->now(rid, attnum);
        if (now == attnum) return attnum;
        s_.renumbering->set.push_back([node = n, now, set]() mutable { return (node.*set)(now); });
        return now;
    }

    Expected<void> var(ast::Expr& e, const ir::Var& n)
    {
        const uint32_t up = n.up().value_or(0);
        if (up >= levels_.size()) return sql_error("XX000", std::format("an L3 column is {} levels up, of {}", up, levels_.size()));
        const RLevel& lv = levels_[levels_.size() - 1 - up];
        if (n.range() >= lv.ranges.size()) return sql_error("XX000", std::format("an L3 column's range {} is not its level's", n.range()));
        const RRange& r = lv.ranges[n.range()];
        e.kind = EK::column;
        const int32_t attno = n.attno();
        if (attno == WholeRow) {
            if (r.qual.empty()) return sql_error("XX000", "an L3 whole-row column of a range of no name");
            e.star = true;
            e.text = r.qual;
            return {};
        }
        e.qual = r.qual;
        if (attno == TableOid) {
            e.text = "tableoid";
            return {};
        }
        if (r.table) {
            const int32_t attnum = number(r.table->oid, n, attno, &ir::Var::set_attno);
            if (attnum > 0) note(r.table->oid, attnum);
            const int i = column_at(*r.table, int16_t(attnum));
            if (i < 0) return sql_error("XX000", std::format("an L3 tree names attnum {}, a column {} does not have", attnum, r.table->name));
            e.text = size_t(i) < r.cols.size() ? r.cols[size_t(i)] : r.table->cols[size_t(i)].name;
            return {};
        }
        if (attno < 1 || size_t(attno) > r.cols.size()) return sql_error("XX000", std::format("an L3 column's number {} is not its range's", attno));
        e.text = r.cols[size_t(attno - 1)];
        if (!r.fields.empty()) note_field(r.fields[size_t(attno - 1)].first, r.fields[size_t(attno - 1)].second);
        return {};
    }

    Expected<void> sublink(ast::Expr& e, const ir::SubLink& n)
    {
        switch (n.kind()) {
            case 1: e.kind = EK::exists; break;
            case 2: e.kind = EK::subquery; break;
            case 3: e.kind = EK::in_query; break;
            case 4: e.kind = EK::array; break;
            default: return sql_error("XX000", std::format("an L3 subquery of kind {}", n.kind()));
        }
        if (auto l = n.lhs()) { LOGOS_TRY_VOID(push(e, *l)); }
        e.op = std::string(n.op().value_or(""));
        e.text = std::string(n.quant().value_or(""));
        e.negated = n.negated().has_value();
        LOGOS_TRY(e.query, query(n.query()));
        return {};
    }

    Expected<void> push(ast::Expr& e, const ir::Expr& x)
    {
        LOGOS_TRY(auto a, expr(x));
        e.args.push_back(std::move(a));
        return {};
    }

    Expected<void> push_all(ast::Expr& e, const Seq<ir::Expr>& xs)
    {
        for (uint64_t i = 0; i < xs.size(); i++) { LOGOS_TRY_VOID(push(e, xs[i])); }
        return {};
    }

    static TypeName type(const ir::TypeRef& t, const Catalog* c)
    {
        TypeName r;
        r.name = std::string(t.name());
        if (auto rid = t.user(); rid && c) {
            if (auto x = user_type_text(*c, *rid, t.dims().value_or(0))) r.name = std::move(*x);   // S4b: its name now
        }
        if (auto m = t.m1()) r.m1 = *m;
        if (auto m = t.m2()) r.m2 = *m;
        if (auto c = t.collation()) r.collation = std::string(*c);
        r.pos = t.pos().value_or(0);
        r.coll_pos = t.coll_pos().value_or(0);
        return r;
    }

    static JsonFormat format(const std::optional<ir::JsonFormat>& f)
    {
        JsonFormat r;
        if (!f) return r;
        r.json = f->json().has_value();
        if (auto x = f->encoding()) r.encoding = std::string(*x);
        r.pos = f->pos().value_or(0);
        r.enc_pos = f->enc_pos().value_or(0);
        return r;
    }

    static JsonClause::Behavior behavior(const std::optional<ir::JsonBehavior>& b)
    {
        JsonClause::Behavior r;
        if (!b) return r;
        r.kind = std::string(b->kind());
        if (auto d = b->def()) r.def = *d;
        r.pos = b->pos().value_or(0);
        return r;
    }

    Expected<void> json(ast::Expr& e, const ir::Json& n)
    {
        e.kind = n.is_json() ? EK::is_json : EK::json_ctor;
        e.negated = n.negated().has_value();
        LOGOS_TRY_VOID(push_all(e, n.args()));
        if (auto hs = n.holes()) {   // a JSON_TABLE column's, ascending
            for (uint64_t i = 0; i < hs->size(); i++) {
                const auto at = size_t((*hs)[i]);
                if (at > e.args.size()) return sql_error("XX000", "a JSON_TABLE column's operands are not those of its places");
                e.args.insert(e.args.begin() + ptrdiff_t(at), nullptr);
            }
        }
        if (auto q = n.query()) { LOGOS_TRY(e.query, query(*q)); }
        if (auto ks = n.agg_order()) { LOGOS_TRY(e.agg_order, sort_keys(*ks)); }
        if (auto f = n.filter()) { LOGOS_TRY(e.filter, expr(*f)); }
        if (auto w = n.over()) { LOGOS_TRY(e.over, window(*w)); }
        auto j = std::make_shared<JsonClause>();
        j->form = std::string(n.form());
        if (auto fs = n.formats()) {
            for (uint64_t i = 0; i < fs->size(); i++) j->formats.push_back(format((*fs)[i]));
        }
        else {
            j->formats.assign(e.args.size(), JsonFormat{});   // none written: none given, one an argument (the parse's)
        }
        j->format = format(n.format());
        if (auto x = n.absent()) j->absent = int8_t(*x);
        if (auto x = n.unique()) j->unique = int8_t(*x);
        if (auto t = n.returning()) {
            j->returning = true;
            j->ret = type(*t, s_.cat);
        }
        j->ret_pos = n.ret_pos().value_or(0);
        j->ret_format = format(n.ret_format());
        if (auto ns = n.names()) {
            for (uint64_t i = 0; i < ns->size(); i++) j->names.emplace_back((*ns)[i].text());
        }
        if (auto x = n.wrapper()) j->wrapper = int8_t(*x);
        if (auto x = n.quotes()) j->quotes = int8_t(*x);
        j->on_empty = behavior(n.on_empty());
        j->on_error = behavior(n.on_error());
        if (auto c = n.column()) j->column = std::string(*c);
        e.json = std::move(j);
        return {};
    }

    const Scope& s_;
    L2Writer w_;   // B2c3c: the tree's document
};


}   // namespace

Expected<Tree> of(ExprRef e, const Scope& s)
{
    LOGOS_TRY(auto doc, lw::WritCtr::make(256));
    Writer w(doc, s);
    LOGOS_TRY(auto root, w.expr(e));
    doc.set_root(root.idl_map().to_anyval());
    return Tree(std::move(doc));
}

Expected<Tree> l2_of(ExprRef e)
{
    // B3f1: sql-ir's writer, deep (the tree copied into a document of its own).
    auto w = L2Writer::deep(L2Writer::fresh(256));
    if (!w.document()) return sql_error("53200", "l2_of: no document");
    auto m = w.write(node_value(e, nullptr));
    if (!m) return sql_error("53200", "l2_of: out of memory");
    lw::WritCtr doc = std::move(w.document()->ctr);
    doc.set_root(m->to_anyval());
    return Tree(std::move(doc));
}

Expected<ExprH> l2_to_ast(const ir::Expr& e)
{
    Scope s;
    s.l2 = true;
    return Reader(s).expr(e);
}

Expected<lw::WritCtr> l2_of(QueryRef q)
{
    // B3d4: sql-ir's writer (the parse's), deep: an AST query's every node written (the laws';
    // an L2 operand of another document is not kept).
    auto w = L2Writer::deep(L2Writer::fresh());
    if (!w.document()) return sql_error("53200", "l2_of: no document");
    const ast::QueryP made = query_ast(q, nullptr);
    if (!made) return sql_error("XX000", "l2_of: no query");
    auto n = w.query(*made, true);
    if (!n) return sql_error("0A000", "not held by L2 (a data-modifying WITH query)");
    lw::WritCtr doc = std::move(w.document()->ctr);
    doc.set_root(n->idl_map_.to_anyval());
    return doc;
}

Expected<ast::QueryP> l2_query_ast(const lw::WritCtr& doc)
{
    Scope s;
    s.l2 = true;
    return query_ast(doc, s);
}

Expected<ExprH> to_ast(const ir::Expr& e, const Scope& s)
{
    return Reader(s).expr(e);
}

Expected<lw::WritCtr> query_of(QueryRef q, const Scope& s)
{
    LOGOS_TRY(auto doc, lw::WritCtr::make(1024));
    Writer w(doc, s);
    LOGOS_TRY(auto root, w.query(q));
    doc.set_root(root.idl_map_.to_anyval());
    return doc;
}

Expected<ast::QueryP> query_ast(const lw::WritCtr& doc, const Scope& s)
{
    auto q = ir::Query::view(doc.root_object());
    if (!q) return sql_error("XX000", "an L3 query's document holds no query");
    return Reader(s).query(*q);
}

Expected<ProgramQuery> program_query(const lw::WritCtr& doc)
{
    ProgramQuery out;
    const auto q = ir::Query::view(doc.root_object());
    if (!q) return sql_error("XX000", "an L3 query's document has no query");
    if (q->ctes() || q->setop() || q->rows() || q->distinct() || q->cond() || q->group_by() || q->having() || q->order_by() || q->limit()
        || q->offset() || q->locking() || !q->ranges() || q->ranges()->size() != 1) {
        return out;
    }
    Expected<void> bad;
    (*q->ranges())[0].visit(overloaded{
        [&](const ir::ProgramRange& p) {
            // Its targets are its columns, each once and in their order: SELECT *.
            const auto ts = q->targets();
            if (!ts || ts->size() != p.cols().size()) return;
            for (uint64_t i = 0; i < ts->size(); i++) {
                int32_t at = 0;
                (*ts)[i].expr().visit(overloaded{[&](const ir::Var& v) { at = v.attno(); }, [](const auto&) {}});
                if (at != int32_t(i) + 1) return;
            }
            out.plain = true;
            out.text = std::string(p.text());
            for (uint64_t i = 0; i < p.inputs().size(); i++) {
                const ir::Query in = p.inputs()[i].query();
                ProgramQuery::Read r;
                (*in.ranges())[0].visit(overloaded{[&](const ir::RelRange& x) { r.rid = x.rid(); }, [](const auto&) {}});
                for (uint64_t c = 0; c < in.targets()->size(); c++) {
                    // The column, coalesce(column, value), or column IS NULL.
                    ir::Expr e = (*in.targets())[c].expr();
                    int32_t at = 0;
                    const auto column = overloaded{[&](const ir::Var& v) { at = v.attno(); }, [](const auto&) {}};
                    e.visit(overloaded{[&](const ir::Func& f) { f.args()[0].visit(column); }, [&](const ir::Is& f) { f.arg().visit(column); }, [&](const ir::Var& v) { at = v.attno(); }, [](const auto&) {}});
                    if (at <= 0 && r.rid) bad = sql_error("XX000", "a Datalog program's table: no column where one is read");
                    r.attnums.push_back(at);
                }
                out.reads.push_back(std::move(r));
            }
        },
        [](const auto&) {}});
    LOGOS_TRY_VOID(std::move(bad));
    return out;
}

Expected<QueryH> query_l2(const lw::WritCtr& doc, const Scope& s)
{
    LOGOS_TRY(auto a, query_ast(doc, s));
    // B3f2: the reading made L2 (a document of its own: the deep writer copies the reader's
    // items), as the parse's query is.
    QueryH h = written_query(*a);
    if (!h) return sql_error("XX000", "a stored query's reading is not held by L2");
    return h;
}

Expected<std::vector<QueryH>> func_body_l2(const lw::WritCtr& doc, const Scope& s)
{
    LOGOS_TRY(auto qs, func_body_ast(doc, s));
    std::vector<QueryH> r;
    for (const auto& q: qs) {
        QueryH h = q ? written_query(*q) : QueryH();
        if (!h) return sql_error("XX000", "a stored function body's reading is not held by L2");
        r.push_back(std::move(h));
    }
    return r;
}

Expected<lw::WritCtr> policy_of(ExprRef using_, ExprRef check, const Scope& s)
{
    if (!s.table) return sql_error("XX000", "a policy's tree is written over its table");
    LOGOS_TRY(auto doc, lw::WritCtr::make(256));
    Writer w(doc, s);
    LOGOS_TRY(auto root, ir::PolicyDef::make(doc));
    if (using_) {
        LOGOS_TRY(auto x, w.expr(using_));
        LOGOS_TRY_VOID(root.set_qual(x));
    }
    if (check) {
        LOGOS_TRY(auto x, w.expr(check));
        LOGOS_TRY_VOID(root.set_check(x));
    }
    doc.set_root(root.idl_map_.to_anyval());
    return doc;
}

Expected<PolicyExprs> policy_ast(const lw::WritCtr& doc, const Scope& s)
{
    if (!s.table) return sql_error("XX000", "a policy's tree is read over its table");
    auto p = ir::PolicyDef::view(doc.root_object());
    if (!p) return sql_error("XX000", "an L3 policy's document holds no policy");
    PolicyExprs r;
    auto read = [&](const ir::Expr& x) -> Expected<ExprH> {
        Reader first(s);
        auto e = first.expr(x);
        if (e || !first.clashed) return e;
        Reader again(s);
        again.apart = true;
        return again.expr(x);
    };
    if (auto x = p->qual()) { LOGOS_TRY(r.using_, read(*x)); }
    if (auto x = p->check()) { LOGOS_TRY(r.check, read(*x)); }
    return r;
}

Expected<lw::WritCtr> func_body_of(std::span<const BodyStatement> stmts, const Catalog& cat, const std::vector<uint64_t>* path,
                                   const std::vector<uint64_t>* params)
{
    LOGOS_TRY(auto doc, lw::WritCtr::make(1024));
    LOGOS_TRY(auto root, ir::FuncBody::make(doc));
    LOGOS_TRY(auto qs, Seq<ir::Query>::make(doc, std::max<size_t>(1, stmts.size())));
    for (const auto& st: stmts) {
        if (!st.query || !st.rec) return sql_error("XX000", "a function body's statement is written with its binding's record");
        Scope s;
        s.cat = &cat;
        s.rec = st.rec;
        s.path = path;
        s.params = params;
        Writer w(doc, s);
        LOGOS_TRY(auto q, w.query(st.query));
        LOGOS_TRY_VOID(qs.push_back(q));
    }
    LOGOS_TRY_VOID(root.set_stmts(qs));
    doc.set_root(root.idl_map_.to_anyval());
    return doc;
}

Expected<std::vector<ast::QueryP>> func_body_ast(const lw::WritCtr& doc, const Scope& s)
{
    auto b = ir::FuncBody::view(doc.root_object());
    if (!b) return sql_error("XX000", "an L3 function body's document holds no body");
    std::vector<ast::QueryP> r;
    const auto qs = b->stmts();
    for (uint64_t i = 0; i < qs.size(); i++) {
        LOGOS_TRY(auto q, Reader(s).query(qs[i]));
        r.push_back(std::move(q));
    }
    return r;
}

Expected<std::vector<Ref>> refs_of(ExprRef e, const Scope& s)
{
    LOGOS_TRY(auto t, of(e, s));
    std::vector<Ref> r;
    Scope in = s;
    in.refs = &r;
    in.type_fields = true;
    LOGOS_TRY_VOID(to_ast(t.root(), in));
    return r;
}

Expected<std::vector<Ref>> refs_of(const lw::WritCtr& doc, DefKind kind, const Catalog& cat, const Table* table, bool types)
{
    std::vector<Ref> r;
    Scope s;
    s.cat = &cat;
    s.table = table;
    s.type_fields = types;
    s.refs = &r;
    Error err;
    bool ok = true;
    auto take = [&](auto&& x) {
        if (!x) {
            err = std::move(x.error());
            ok = false;
        }
    };
    switch (kind) {
        case DefKind::query: take(query_ast(doc, s)); break;
        case DefKind::policy: take(policy_ast(doc, s)); break;
        case DefKind::body: take(func_body_ast(doc, s)); break;
    }
    if (!ok) return Unexpected(std::move(err));
    std::ranges::sort(r);
    r.erase(std::unique(r.begin(), r.end()), r.end());
    return r;
}

namespace {

struct Named {
    std::vector<uint64_t> rids;

    void rid(l2::Map m, uint8_t key)
    {
        if (const uint64_t r = l2::num<uint64_t>(m, key, 0)) rids.push_back(r);
    }
    void map(l2::Map m)
    {
        switch (m.schema_type_code()) {
            case ir::Func::idl_code: rid(m, 7); rid(m, 13); break;   // fn_rid; of
            case ir::Field::idl_code: rid(m, 4); break;      // of: a field's type (S10)
            case ir::ArgRef::idl_code: rid(m, 3); break;     // of
            case ir::Name::idl_code: rid(m, 2); break;       // of
            case ir::Lit::idl_code: rid(m, 3); break;        // rel: a regclass constant's
            case ir::RelRange::idl_code: rid(m, 1); break;
            case ir::TypeRef::idl_code: rid(m, 5); break;    // user
            default: break;
        }
        for (uint8_t k = 0; k < 52; k++) value(m.get(k), m.holder());
    }
    void value(const lw::AnyVal& v, lw::MemHolder* h)
    {
        if (lw::is_ref_of(v, lw::tc::TINYMAP)) map(l2::Map(v, h));
        else if (lw::is_ref_of(v, lw::tc::ARRAY)) {
            const lw::ArrayRef a(v, h);
            for (uint64_t i = 0; i < a.size(); i++) value(a.get(i), h);
        }
    }
};

// S10: the nodes that name a field of a type: what gives each its name now.
struct FieldUses {
    uint64_t of;
    std::string_view from, to;
    std::vector<std::function<Expected<void>()>> set{};

    template <typename Node>
    void use(l2::Map m, uint8_t rid, uint8_t name, const lw::Object& o, Expected<void> (*rename)(Node&, std::string_view))
    {
        if (l2::num<uint64_t>(m, rid, 0) != of || l2::str(m, name) != from) return;
        if (auto n = Node::view(o)) set.push_back([node = *n, rename, now = to]() mutable { return rename(node, now); });
    }
    // S18: a view's range keeps its columns' names, the range's own aliases first.
    void view_range(const lw::Object& o)
    {
        const auto r = ir::RelRange::view(o);
        if (!r || r->rid() != of || !r->cols()) return;
        const auto cols = *r->cols();
        for (uint64_t i = r->col_aliases() ? r->col_aliases()->size() : 0; i < cols.size(); i++) {
            if (cols[i].text() == from) set.push_back([node = cols[i], now = to]() mutable { return node.set_text(now); });
        }
    }
    void map(const lw::AnyVal& v, lw::MemHolder* h)
    {
        const l2::Map m(v, h);
        const lw::Object o(v, h);
        switch (m.schema_type_code()) {
            case ir::Func::idl_code: use<ir::Func>(m, 13, 47, o, [](ir::Func& n, std::string_view s) { return n.set_text(s); }); break;
            case ir::Field::idl_code: use<ir::Field>(m, 4, 2, o, [](ir::Field& n, std::string_view s) { return n.set_name(s); }); break;
            case ir::ArgRef::idl_code: use<ir::ArgRef>(m, 3, 2, o, [](ir::ArgRef& n, std::string_view s) { return n.set_field(s); }); break;
            case ir::Name::idl_code: use<ir::Name>(m, 2, 1, o, [](ir::Name& n, std::string_view s) { return n.set_text(s); }); break;
            case ir::RelRange::idl_code: view_range(o); break;
            default: break;
        }
        for (uint8_t k = 0; k < 52; k++) value(m.get(k), m.holder());
    }
    void value(const lw::AnyVal& v, lw::MemHolder* h)
    {
        if (lw::is_ref_of(v, lw::tc::TINYMAP)) map(v, h);
        else if (lw::is_ref_of(v, lw::tc::ARRAY)) {
            const lw::ArrayRef a(v, h);
            for (uint64_t i = 0; i < a.size(); i++) value(a.get(i), h);
        }
    }
};

}   // namespace

uint64_t composite_rid(const Catalog& c, const SqlType& t)
{
    const auto* n = t.id == TypeId::record && t.mod >= 0 ? record_shape_name(t.mod) : nullptr;
    if (!n) return 0;
    if (const auto it = c.rid_of.find(n->oid); it != c.rid_of.end()) return it->second;
    auto row = [&](uint64_t rid) {
        const auto it = c.key_oids.find({rid, 't', std::string()});
        return it != c.key_oids.end() && it->second == n->oid;
    };
    for (const auto& [k, x]: c.tables) {
        if (row(x->oid)) return x->oid;
    }
    for (const auto& [k, x]: c.views) {
        if (row(x.oid)) return x.oid;
    }
    return 0;
}

uint64_t field_owner(const Catalog& c, const Resolutions& rec, const void* x)
{
    if (const auto t = rec.types.find(x); t != rec.types.end()) {
        if (const uint64_t rid = composite_rid(c, t->second)) return rid;
    }
    // A function's result of a table's row type: an unnamed shape.
    const auto r = rec.nodes.find(x);
    if (r == rec.nodes.end() || r->second.kind != Resolution::K::function) return 0;
    const auto f = c.functions.find(r->second.rid);
    return f == c.functions.end() ? 0 : f->second->ret_rowtype;
}

Expected<bool> rename_field(lw::WritCtr& doc, uint64_t of, std::string_view from, std::string_view to)
{
    FieldUses u{of, from, to};
    if (doc) u.value(doc.root(), doc.holder());
    for (auto& set: u.set) { LOGOS_TRY_VOID(set()); }
    return !u.set.empty();
}

std::vector<uint64_t> named_objects(const lw::WritCtr& doc)
{
    Named n;
    if (doc) n.value(doc.root(), doc.holder());
    std::ranges::sort(n.rids);
    n.rids.erase(std::unique(n.rids.begin(), n.rids.end()), n.rids.end());
    return std::move(n.rids);
}

Expected<std::vector<uint64_t>> named_objects(ExprRef e, const Scope& s)
{
    LOGOS_TRY(auto t, of(e, s));
    return named_objects(t.doc());
}

Expected<bool> names_constraint(const lw::WritCtr& body, const Catalog& cat, uint64_t rel, std::string_view name)
{
    ConstraintUse u{rel, std::string(name)};
    Scope s;
    s.cat = &cat;
    s.constraint = &u;
    LOGOS_TRY_VOID(func_body_ast(body, s));
    return u.found;
}

Expected<bool> rename_constraint(lw::WritCtr& body, const Catalog& cat, uint64_t rel, std::string_view name, std::string_view now)
{
    ConstraintUse u{rel, std::string(name), std::string(now)};
    Scope s;
    s.cat = &cat;
    s.constraint = &u;
    LOGOS_TRY_VOID(func_body_ast(body, s));
    for (const auto& set: u.set) { LOGOS_TRY_VOID(set()); }
    return u.found;
}

Expected<bool> renumber(lw::WritCtr& doc, DefKind kind, const Catalog& cat, Renumbering& r, const Table* table)
{
    r.set.clear();
    Scope s;
    s.cat = &cat;
    s.table = table;
    s.renumbering = &r;
    // Read whole first: what is read twice is numbered once.
    switch (kind) {
        case DefKind::query: { LOGOS_TRY_VOID(query_ast(doc, s)); break; }
        case DefKind::policy: { LOGOS_TRY_VOID(policy_ast(doc, s)); break; }
        case DefKind::body: { LOGOS_TRY_VOID(func_body_ast(doc, s)); break; }
    }
    for (const auto& set: r.set) {
        LOGOS_TRY_VOID(set());
    }
    return !r.set.empty();
}

bool equal(const Tree& a, const Tree& b) noexcept
{
    return lw::writ_equal(a.root_value(), b.root_value());
}

uint64_t hash(const Tree& t) noexcept
{
    return lw::writ_hash(t.root_value());
}

namespace {

// S6c: a stored expression's source as written, as its definition keeps it (B2c4b: its
// handle's).
std::optional<std::string_view> src_of(const ExprH& e) noexcept { return e.src(); }

// S6c: the tree a definition's tree made, with the source the definition keeps.
ExprH with_src(const ExprH& e, const std::optional<std::string_view>& src)
{
    if (!e || !src) return e;
    return e.with_src(*src);
}

}   // namespace

Expected<lw::WritCtr> index_def(const Index& ix, const Table& t, const Catalog* c)
{
    LOGOS_TRY(auto doc, lw::WritCtr::make(256));
    const Scope s{&t, false, false, c};
    Writer w(doc, s);
    auto col = [&](int pos) -> Expected<int32_t> {
        if (pos < 0 || size_t(pos) >= t.cols.size()) return sql_error("XX000", std::format("index {}: a column of no position {}", ix.name, pos));
        return int32_t(attnum_of(t, size_t(pos)));
    };
    auto params = [&](const std::vector<std::pair<std::string, std::string>>& xs) -> Expected<Seq<ir::Param>> {
        LOGOS_TRY(auto r, Seq<ir::Param>::make(doc, xs.size()));
        for (const auto& [n, v]: xs) {
            LOGOS_TRY(auto p, ir::Param::make(doc));
            LOGOS_TRY_VOID(p.set_name(n));
            LOGOS_TRY_VOID(p.set_value(v));
            LOGOS_TRY_VOID(r.push_back(p));
        }
        return r;
    };
    LOGOS_TRY(auto d, ir::IndexDef::make(doc));
    LOGOS_TRY(auto keys, Seq<ir::IndexKey>::make(doc, ix.cols.size()));
    for (size_t i = 0; i < ix.cols.size(); i++) {
        LOGOS_TRY(auto k, ir::IndexKey::make(doc));
        ExprRef e = i < ix.exprs.size() ? ExprRef(ix.exprs[i]) : ExprRef();
        if (e) {
            LOGOS_TRY(auto x, w.expr(e));
            LOGOS_TRY_VOID(k.set_expr(x));
            LOGOS_TRY_VOID(k.set_src(src_of(ix.exprs[i])));
        }
        else {
            LOGOS_TRY(auto a, col(ix.cols[i]));
            LOGOS_TRY_VOID(k.set_attnum(a));
        }
        if (i < ix.opclasses.size()) {
            LOGOS_TRY_VOID(k.set_opclass(text(ix.opclasses[i])));
        }
        if (i < ix.options.size() && ix.options[i]) {
            LOGOS_TRY_VOID(k.set_option(int32_t(ix.options[i])));
        }
        LOGOS_TRY_VOID(keys.push_back(k));
    }
    LOGOS_TRY_VOID(d.set_keys(keys));
    if (!ix.include.empty()) {
        LOGOS_TRY(auto inc, Seq<ir::ColRef>::make(doc, ix.include.size()));
        for (int c: ix.include) {
            LOGOS_TRY(auto r, ir::ColRef::make(doc));
            LOGOS_TRY(auto a, col(c));
            LOGOS_TRY_VOID(r.set_attnum(a));
            LOGOS_TRY_VOID(inc.push_back(r));
        }
        LOGOS_TRY_VOID(d.set_include(inc));
    }
    if (ix.where) {
        LOGOS_TRY(auto x, w.expr(*ix.where));
        LOGOS_TRY_VOID(d.set_predicate(x));
        LOGOS_TRY_VOID(d.set_predicate_src(src_of(ix.where)));
    }
    LOGOS_TRY_VOID(d.set_unique(flag(ix.unique)));
    if (ix.gin) {
        LOGOS_TRY_VOID(d.set_method(std::string_view(ix.gist ? "gist" : "gin")));
    }
    LOGOS_TRY_VOID(d.set_opclass(text(ix.opclass)));
    if (!ix.opclass_params.empty()) {
        LOGOS_TRY(auto ps, params(ix.opclass_params));
        LOGOS_TRY_VOID(d.set_opclass_params(ps));
    }
    LOGOS_TRY_VOID(d.set_nulls_not_distinct(flag(ix.nulls_not_distinct)));
    if (!ix.reloptions.empty()) {
        LOGOS_TRY(auto ps, params(ix.reloptions));
        LOGOS_TRY_VOID(d.set_reloptions(ps));
    }
    doc.set_root(d.idl_map_.to_anyval());
    return doc;
}

Expected<void> index_from_def(const lw::Object& def, const Table& t, Index& ix, const Catalog* c)
{
    auto d = ir::IndexDef::view(def);
    if (!d) return sql_error("XX000", std::format("index {}: its definition is not an index's", ix.name));
    const Scope s{&t, false, false, c};
    auto pos = [&](int32_t attnum) -> Expected<int> {
        const int c = column_at(t, int16_t(attnum));
        if (c < 0) return sql_error("XX000", std::format("index {}: its column of attnum {} is not its table's", ix.name, attnum));
        return c;
    };
    auto params = [](const std::optional<Seq<ir::Param>>& ps) {
        std::vector<std::pair<std::string, std::string>> r;
        if (!ps) return r;
        for (uint64_t i = 0; i < ps->size(); i++) r.emplace_back((*ps)[i].name(), (*ps)[i].value());
        return r;
    };
    ix.cols.clear();
    ix.exprs.clear();
    ix.options.clear();
    ix.opclasses.clear();
    const auto keys = d->keys();
    bool any_opclass = false, any_option = false;
    for (uint64_t i = 0; i < keys.size(); i++) {
        const ir::IndexKey k = keys[i];
        if (auto x = k.expr()) {
            LOGOS_TRY(auto e, to_ast(*x, s));
            ix.cols.push_back(-1);
            ix.exprs.push_back(with_src(std::move(e), k.src()));
        }
        else {
            LOGOS_TRY(auto c, pos(k.attnum().value_or(0)));
            ix.cols.push_back(c);
            ix.exprs.push_back(nullptr);
        }
        const auto oc = k.opclass();
        ix.opclasses.emplace_back(oc ? std::string(*oc) : std::string());
        any_opclass = any_opclass || oc;
        ix.options.push_back(int16_t(k.option().value_or(0)));
        any_option = any_option || k.option();
    }
    if (!any_opclass) ix.opclasses.clear();
    if (!any_option) ix.options.clear();
    ix.include.clear();
    if (auto inc = d->include()) {
        for (uint64_t i = 0; i < inc->size(); i++) {
            LOGOS_TRY(auto c, pos((*inc)[i].attnum()));
            ix.include.push_back(c);
        }
    }
    ix.where = nullptr;
    if (auto p = d->predicate()) {
        LOGOS_TRY(ix.where, to_ast(*p, s));
        ix.where = with_src(ix.where, d->predicate_src());
    }
    ix.unique = d->unique().has_value();
    const auto m = d->method();
    ix.gin = m && (*m == "gin" || *m == "gist");
    ix.gist = m && *m == "gist";
    const auto oc = d->opclass();
    ix.opclass = oc ? std::string(*oc) : std::string();
    ix.opclass_params = params(d->opclass_params());
    ix.nulls_not_distinct = d->nulls_not_distinct().has_value();
    ix.reloptions = params(d->reloptions());
    if (!ix.derived()) ix.exprs.clear();
    return {};
}

namespace {

// A user type a column's type names (its modifier the type's description): an enum's,
// a range's or its multirange's, a composite's; an array's element's.
std::shared_ptr<const UserType> user_type_of_type(SqlType t, const Catalog& c)
{
    const TypeId id = t.id == TypeId::array ? t.elem : t.id;
    if (t.mod < 0 || t.is_vector()) return nullptr;
    char kind = 0;
    if (id == TypeId::enum_) kind = 'e';
    else if ((id == TypeId::range || id == TypeId::multirange) && t.mod >= BuiltinRanges) kind = 'r';
    else if (id == TypeId::record) kind = 'c';
    if (!kind) return nullptr;
    for (const auto& [k, u]: c.types) {
        if (u->kind == kind && u->mod == t.mod) return u;
    }
    return nullptr;
}

std::shared_ptr<const UserType> user_type_by_rid(uint64_t rid, const Catalog& c)
{
    for (const auto& [k, u]: c.types) {
        if (u->oid == rid) return u;
    }
    return nullptr;
}

bool user_type_kind(SqlType t) noexcept
{
    const TypeId id = t.id == TypeId::array ? t.elem : t.id;
    if (t.mod < 0 || t.is_vector()) return false;
    return id == TypeId::enum_ || id == TypeId::record || ((id == TypeId::range || id == TypeId::multirange) && t.mod >= BuiltinRanges);
}

Expected<ir::ColType> col_type(lw::WritCtr& doc, SqlType t, const Catalog& c, std::string_view what)
{
    LOGOS_TRY(auto r, ir::ColType::make(doc));
    LOGOS_TRY_VOID(r.set_type_id(uint8_t(t.id)));
    if (t.elem != TypeId::unknown) { LOGOS_TRY_VOID(r.set_elem(uint8_t(t.elem))); }
    if (user_type_kind(t)) {
        auto u = user_type_of_type(t, c);
        if (!u) return sql_error("XX000", std::format("{}: its type's description is no user type's", what));
        LOGOS_TRY_VOID(r.set_user(u->oid));
    }
    else if (t.mod != -1) {
        LOGOS_TRY_VOID(r.set_mod(t.mod));
    }
    if (t.coll && t.coll != CollIndeterminate) {
        const UserCollation* uc = nullptr;
        for (const auto& [k, x]: c.collations) {
            if (x->id == t.coll) uc = x.get();
        }
        if (uc) { LOGOS_TRY_VOID(r.set_coll(uc->oid)); }
        else { LOGOS_TRY_VOID(r.set_coll_name(std::string_view(collation_desc(t.coll).name))); }
    }
    return r;
}

Expected<SqlType> col_type_of(const ir::ColType& r, const Catalog& c, std::string_view what)
{
    if (r.type_id() > uint8_t(TypeId::last_) || r.elem().value_or(0) > uint8_t(TypeId::last_)) {
        return sql_error("XX000", std::format("{}: a type of no TypeId {}", what, r.type_id()));
    }
    SqlType t{TypeId(r.type_id()), r.mod().value_or(-1), TypeId(r.elem().value_or(0))};
    if (auto rid = r.user()) {
        auto u = user_type_by_rid(*rid, c);
        if (!u) return sql_error("XX000", std::format("{}: its type, object {}, is not the catalog's", what, *rid));
        t.mod = u->mod;
    }
    if (auto rid = r.coll()) {
        const UserCollation* uc = nullptr;
        for (const auto& [k, x]: c.collations) {
            if (x->oid == *rid) uc = x.get();
        }
        if (!uc) return sql_error("XX000", std::format("{}: its collation, object {}, is not the catalog's", what, *rid));
        t.coll = uc->id;
    }
    else if (auto n = r.coll_name()) {
        auto id = builtin_collation(*n);
        if (!id) return sql_error("XX000", std::format("{}: no built-in collation {}", what, *n));
        t.coll = *id;
    }
    return t;
}

template <typename T>
Expected<std::optional<Seq<T>>> opt_seq(lw::WritCtr& doc, size_t n)
{
    if (!n) return std::optional<Seq<T>>{};
    LOGOS_TRY(auto r, Seq<T>::make(doc, n));
    return std::optional<Seq<T>>(r);
}

Expected<Seq<ir::ColRef>> col_refs(lw::WritCtr& doc, const Table& t, const std::vector<int>& cols, std::string_view what)
{
    LOGOS_TRY(auto r, Seq<ir::ColRef>::make(doc, cols.size()));
    for (int c: cols) {
        if (c < 0 || size_t(c) >= t.cols.size()) return sql_error("XX000", std::format("{}: a column of no position {}", what, c));
        LOGOS_TRY(auto x, ir::ColRef::make(doc));
        LOGOS_TRY_VOID(x.set_attnum(attnum_of(t, size_t(c))));
        LOGOS_TRY_VOID(r.push_back(x));
    }
    return r;
}

Expected<std::vector<int>> positions(const Table& t, const Seq<ir::ColRef>& xs, std::string_view what)
{
    std::vector<int> r;
    for (uint64_t i = 0; i < xs.size(); i++) {
        const int c = column_at(t, int16_t(xs[i].attnum()));
        if (c < 0) return sql_error("XX000", std::format("{}: no column of attnum {}", what, xs[i].attnum()));
        r.push_back(c);
    }
    return r;
}

}   // namespace

Expected<lw::WritCtr> table_def(const Table& t, const Catalog& c, bool sources)
{
    auto src = [&](const ExprH& e) { return sources ? src_of(e) : std::nullopt; };
    LOGOS_TRY(auto doc, lw::WritCtr::make(1024));
    const Scope s{&t, false, false, &c};
    Writer w(doc, s);
    LOGOS_TRY(auto d, ir::TableDef::make(doc));
    LOGOS_TRY(auto cols, Seq<ir::ColumnDef>::make(doc, t.cols.size()));
    for (size_t i = 0; i < t.cols.size(); i++) {
        const Column& col = t.cols[i];
        const std::string what = std::format("{}.{}", t.name, col.name);
        LOGOS_TRY(auto x, ir::ColumnDef::make(doc));
        LOGOS_TRY_VOID(x.set_name(col.name));
        LOGOS_TRY_VOID(x.set_attnum(attnum_of(t, i)));
        LOGOS_TRY(auto ty, col_type(doc, col.type, c, what));
        LOGOS_TRY_VOID(x.set_ty(ty));
        LOGOS_TRY_VOID(x.set_not_null(flag(col.not_null)));
        LOGOS_TRY_VOID(x.set_nn_name(text(col.nn_name)));
        LOGOS_TRY_VOID(x.set_nn_merged(flag(col.nn_merged && col.not_null)));   // (keytree_text's: a NOT NULL's)
        if (col.default_ && !col.domain_default) {
            LOGOS_TRY(auto e, w.expr(*col.default_));
            LOGOS_TRY_VOID(x.set_default(e));
            LOGOS_TRY_VOID(x.set_default_src(src(col.default_)));
        }
        if (col.identity) { LOGOS_TRY_VOID(x.set_identity(uint8_t(col.identity))); }
        if (col.domain) { LOGOS_TRY_VOID(x.set_domain(col.domain)); }
        if (col.domain_elem) { LOGOS_TRY_VOID(x.set_domain_elem(col.domain_elem)); }
        if (col.generated) {
            LOGOS_TRY(auto e, w.expr(*col.generated));
            LOGOS_TRY_VOID(x.set_generated(e));
            LOGOS_TRY_VOID(x.set_gen_src(src(col.generated)));
        }
        if (col.gen_kind) { LOGOS_TRY_VOID(x.set_gen_kind(uint8_t(col.gen_kind))); }
        if (col.gen_seq) { LOGOS_TRY_VOID(x.set_gen_seq(col.gen_seq)); }
        if (col.own_nn || col.own_default) {   // S4d (a partition's)
            LOGOS_TRY_VOID(x.set_own(uint8_t((col.own_nn ? 1 : 0) | (col.own_default ? 2 : 0))));
        }
        LOGOS_TRY_VOID(cols.push_back(x));
    }
    LOGOS_TRY_VOID(d.set_columns(cols));
    LOGOS_TRY_VOID(d.set_natts(int32_t(t.natts)));
    LOGOS_TRY(auto checks, opt_seq<ir::CheckDef>(doc, t.checks.size()));
    for (const auto& k: t.checks) {
        if (!k.expr) return sql_error("XX000", std::format("{}: CHECK {} without its expression", t.name, k.name));
        LOGOS_TRY(auto x, ir::CheckDef::make(doc));
        LOGOS_TRY_VOID(x.set_name(k.name));
        LOGOS_TRY(auto e, w.expr(*k.expr));
        LOGOS_TRY_VOID(x.set_expr(e));
        LOGOS_TRY_VOID(x.set_not_valid(flag(!k.validated)));
        LOGOS_TRY_VOID(x.set_not_local(flag(!k.local)));
        if (k.inherited) { LOGOS_TRY_VOID(x.set_inherited(int32_t(k.inherited))); }
        LOGOS_TRY_VOID(x.set_src(src(k.expr)));
        LOGOS_TRY_VOID(checks->push_back(x));
    }
    LOGOS_TRY_VOID(d.set_checks(checks));
    const size_t nkeys = size_t(std::ranges::count_if(t.uniques, [](const UniqueKey& u) { return !u.index; }));
    LOGOS_TRY(auto keys, opt_seq<ir::KeyDef>(doc, nkeys));
    for (const auto& u: t.uniques) {
        if (u.index) continue;   // its index's
        const std::string what = std::format("{}'s key {}", t.name, u.name);
        LOGOS_TRY(auto x, ir::KeyDef::make(doc));
        LOGOS_TRY_VOID(x.set_name(u.name));
        LOGOS_TRY(auto kc, col_refs(doc, t, u.cols, what));
        LOGOS_TRY_VOID(x.set_cols(kc));
        LOGOS_TRY_VOID(x.set_primary(flag(u.primary)));
        LOGOS_TRY_VOID(x.set_parent(text(u.parent)));
        LOGOS_TRY_VOID(x.set_made_inh(flag(u.made_inh)));
        LOGOS_TRY_VOID(x.set_invalid(flag(u.invalid)));
        if (!u.include.empty()) {
            LOGOS_TRY(auto inc, col_refs(doc, t, u.include, what));
            LOGOS_TRY_VOID(x.set_include(inc));
        }
        LOGOS_TRY_VOID(keys->push_back(x));
    }
    LOGOS_TRY_VOID(d.set_keys(keys));
    LOGOS_TRY_VOID(d.set_rls(flag(t.rls)));
    LOGOS_TRY_VOID(d.set_rls_force(flag(t.rls_force)));
    LOGOS_TRY_VOID(d.set_unlogged(flag(t.unlogged)));
    if (!t.reloptions.empty()) {
        LOGOS_TRY(auto ps, Seq<ir::Param>::make(doc, t.reloptions.size()));
        for (const auto& [n, v]: t.reloptions) {
            LOGOS_TRY(auto p, ir::Param::make(doc));
            LOGOS_TRY_VOID(p.set_name(n));
            LOGOS_TRY_VOID(p.set_value(v));
            LOGOS_TRY_VOID(ps.push_back(p));
        }
        LOGOS_TRY_VOID(d.set_reloptions(ps));
    }
    if (t.part_spec) {
        LOGOS_TRY(auto ps, ir::PartSpec::make(doc));
        LOGOS_TRY_VOID(ps.set_strategy(t.part_spec->strategy));
        LOGOS_TRY(auto pk, Seq<ir::PartKey>::make(doc, t.part_spec->keys.size()));
        for (const auto& k: t.part_spec->keys) {
            LOGOS_TRY(auto x, ir::PartKey::make(doc));
            if (k.expr) {
                LOGOS_TRY(auto e, w.expr(*k.expr));
                LOGOS_TRY_VOID(x.set_expr(e));
                LOGOS_TRY_VOID(x.set_src(src(k.expr)));
            }
            else {
                const int pos = t.find(k.col);
                if (pos < 0) return sql_error("XX000", std::format("{}: its partition key's column {} is not its", t.name, k.col));
                LOGOS_TRY_VOID(x.set_attnum(attnum_of(t, size_t(pos))));
            }
            LOGOS_TRY_VOID(x.set_collation(text(k.collation)));
            LOGOS_TRY_VOID(x.set_opclass(text(k.opclass)));
            LOGOS_TRY_VOID(pk.push_back(x));
        }
        LOGOS_TRY_VOID(ps.set_keys(pk));
        LOGOS_TRY_VOID(d.set_part(ps));
    }
    if (t.partition() && t.part_bound) {   // S4d: its bound, as datums
        const auto& pb = *t.part_bound;
        LOGOS_TRY(auto b, ir::PartBound::make(doc));
        LOGOS_TRY_VOID(b.set_kind(uint8_t(pb.kind)));
        auto datums = [&](const std::vector<ExprH>& es) -> Expected<std::optional<Seq<ir::PartDatum>>> {
            if (es.empty()) return std::optional<Seq<ir::PartDatum>>{};
            LOGOS_TRY(auto r, Seq<ir::PartDatum>::make(doc, es.size()));
            for (const auto& e: es) {
                LOGOS_TRY(auto x, ir::PartDatum::make(doc));
                char kind = 'v';
                std::string text;
                if (e->kind() == EK::column && e->qual().empty() && (e->text() == "minvalue" || e->text() == "maxvalue")) {
                    kind = e->text() == "minvalue" ? 'n' : 'x';
                }
                else if (e->kind() == EK::literal && e->lit() == Lit::null) kind = '0';
                else if (e->kind() == EK::literal) text = e->text();
                else if (e->kind() == EK::unary && e->op() == "-" && e->args().size() == 1 && e->args()[0].kind() == EK::literal) {
                    text = "-" + std::string(e->args()[0].text());
                }
                else {
                    return sql_error("XX000", std::format("{}: a value of its partition bound is not a constant", t.name));
                }
                LOGOS_TRY_VOID(x.set_kind(uint8_t(kind)));
                if (kind == 'v') { LOGOS_TRY_VOID(x.set_text(std::string_view(text))); }
                LOGOS_TRY_VOID(r.push_back(x));
            }
            return std::optional<Seq<ir::PartDatum>>{r};
        };
        LOGOS_TRY(auto vs, datums(pb.values));
        LOGOS_TRY_VOID(b.set_values(vs));
        LOGOS_TRY(auto lo, datums(pb.lower));
        LOGOS_TRY_VOID(b.set_lower(lo));
        LOGOS_TRY(auto up, datums(pb.upper));
        LOGOS_TRY_VOID(b.set_upper(up));
        for (const auto& [name, val]: pb.hash) {
            if (name == "modulus") { LOGOS_TRY_VOID(b.set_modulus(val.first)); }
            else if (name == "remainder") { LOGOS_TRY_VOID(b.set_remainder(val.first)); }
        }
        LOGOS_TRY_VOID(d.set_bound(b));
    }
    doc.set_root(d.idl_map_.to_anyval());
    return doc;
}

std::optional<std::string> partition_bound_text(const lw::Object& def)
{
    auto d = ir::TableDef::view(def);
    if (!d) return std::nullopt;
    auto b = d->bound();
    if (!b) return std::nullopt;
    auto list = [](const std::optional<Seq<ir::PartDatum>>& ds) {
        std::string r;
        if (!ds) return r;
        for (uint64_t i = 0; i < ds->size(); i++) {
            const ir::PartDatum x = (*ds)[i];
            if (i) r += ", ";
            switch (char(x.kind())) {
                case 'n': r += "MINVALUE"; break;
                case 'x': r += "MAXVALUE"; break;
                case '0': r += "NULL"; break;
                default: {
                    r += '\'';
                    for (char c: x.text().value_or("")) {
                        if (c == '\'') r += '\'';
                        r += c;
                    }
                    r += '\'';
                }
            }
        }
        return r;
    };
    switch (char(b->kind())) {
        case 'l': return "FOR VALUES IN (" + list(b->values()) + ")";
        case 'r': return "FOR VALUES FROM (" + list(b->lower()) + ") TO (" + list(b->upper()) + ")";
        case 'h': return std::format("FOR VALUES WITH (MODULUS {}, REMAINDER {})", b->modulus().value_or(0), b->remainder().value_or(0));
        default: return std::string("DEFAULT");
    }
}

Expected<void> table_from_def(const lw::Object& def, const Catalog& c, Table& t)
{
    auto d = ir::TableDef::view(def);
    if (!d) return sql_error("XX000", std::format("table {}: its definition is not a table's", t.name));
    const auto cols = d->columns();
    t.cols.clear();
    t.cols.reserve(cols.size());
    // The columns first: the expressions' attnums are theirs.
    for (uint64_t i = 0; i < cols.size(); i++) {
        const ir::ColumnDef x = cols[i];
        Column col;
        col.name = x.name();
        const std::string what = std::format("{}.{}", t.name, col.name);
        col.attnum = int16_t(x.attnum());
        LOGOS_TRY(col.type, col_type_of(x.ty(), c, what));
        col.not_null = x.not_null().has_value();
        if (auto n = x.nn_name()) col.nn_name = *n;
        col.nn_merged = x.nn_merged().has_value();
        col.identity = char(x.identity().value_or(0));
        col.domain = x.domain().value_or(0);
        col.domain_elem = x.domain_elem().value_or(0);
        col.gen_kind = char(x.gen_kind().value_or(0));
        col.gen_seq = x.gen_seq().value_or(0);
        const uint8_t own = x.own().value_or(0);   // S4d
        col.own_nn = own & 1;
        col.own_default = own & 2;
        t.cols.push_back(std::move(col));
    }
    t.natts = int16_t(d->natts());
    const Scope s{&t, false, false, &c};
    for (uint64_t i = 0; i < cols.size(); i++) {
        const ir::ColumnDef x = cols[i];
        Column& col = t.cols[i];
        if (auto e = x.default_()) {
            LOGOS_TRY(col.default_, to_ast(*e, s));
            col.default_ = with_src(col.default_, x.default_src());
        }
        else if (col.domain) {
            // G3b: a domain's column without a DEFAULT of its own: the domain's now.
            auto u = user_type_by_rid(col.domain, c);
            if (!u) return sql_error("XX000", std::format("{}.{}: its domain, object {}, is not the catalog's", t.name, col.name, col.domain));
            if (u->default_) {
                col.default_ = u->default_;
                col.domain_default = true;
            }
        }
        if (auto e = x.generated()) {
            LOGOS_TRY(col.generated, to_ast(*e, s));
            col.generated = with_src(col.generated, x.gen_src());
        }
    }
    t.checks.clear();
    if (auto ks = d->checks()) {
        for (uint64_t i = 0; i < ks->size(); i++) {
            const ir::CheckDef x = (*ks)[i];
            Table::Check k;
            k.name = x.name();
            LOGOS_TRY(k.expr, to_ast(x.expr(), s));
            k.expr = with_src(k.expr, x.src());
            k.validated = !x.not_valid();
            k.local = !x.not_local();
            k.inherited = int16_t(x.inherited().value_or(0));
            t.checks.push_back(std::move(k));
        }
    }
    t.uniques.clear();
    if (auto ks = d->keys()) {
        for (uint64_t i = 0; i < ks->size(); i++) {
            const ir::KeyDef x = (*ks)[i];
            UniqueKey u;
            u.name = x.name();
            const std::string what = std::format("{}'s key {}", t.name, u.name);
            LOGOS_TRY(u.cols, positions(t, x.cols(), what));
            u.primary = x.primary().has_value();
            if (auto p = x.parent()) u.parent = *p;
            u.made_inh = x.made_inh().has_value();
            u.invalid = x.invalid().has_value();
            if (auto inc = x.include()) {
                LOGOS_TRY(u.include, positions(t, *inc, what));
            }
            t.uniques.push_back(std::move(u));
        }
    }
    t.rls = d->rls().has_value();
    t.rls_force = d->rls_force().has_value();
    t.unlogged = d->unlogged().has_value();
    t.reloptions.clear();
    if (auto ps = d->reloptions()) {
        for (uint64_t i = 0; i < ps->size(); i++) t.reloptions.emplace_back((*ps)[i].name(), (*ps)[i].value());
    }
    t.part_spec = nullptr;
    if (auto p = d->part()) {
        auto ps = std::make_shared<PartSpecDef>();
        ps->strategy = p->strategy();
        const auto keys = p->keys();
        for (uint64_t i = 0; i < keys.size(); i++) {
            const ir::PartKey x = keys[i];
            PartKeyDef k;
            if (auto e = x.expr()) {
                LOGOS_TRY(k.expr, to_ast(*e, s));
                k.expr = with_src(k.expr, x.src());
            }
            else {
                const int pos = column_at(t, int16_t(x.attnum().value_or(0)));
                if (pos < 0) return sql_error("XX000", std::format("{}: its partition key's attnum {} is no column's", t.name, x.attnum().value_or(0)));
                k.col = t.cols[size_t(pos)].name;
            }
            if (auto n = x.collation()) k.collation = *n;
            if (auto n = x.opclass()) k.opclass = *n;
            ps->keys.push_back(std::move(k));
        }
        t.part_spec = std::move(ps);
    }
    return {};
}

namespace {

template <typename T>
bool same_view(const T& a, const T& b) noexcept
{
    if constexpr (requires { a.array(); }) {
        if (a.size() != b.size()) return false;
        for (uint64_t i = 0; i < a.size(); i++) {
            if (!same_view(a[i], b[i])) return false;
        }
        return true;
    }
    else if constexpr (requires { a.idl_map_; }) {
        return lw::writ_equal(a.idl_map_.to_anyval(), b.idl_map_.to_anyval());
    }
    else {
        return lw::writ_equal(a.idl_map().to_anyval(), b.idl_map().to_anyval());
    }
}

}   // namespace

Expected<void> reread_expressions(const lw::Object& def, const Catalog& c, Table& t)
{
    Table r;
    r.name = t.name;
    LOGOS_TRY_VOID(table_from_def(def, c, r));
    if (r.cols.size() != t.cols.size() || r.checks.size() != t.checks.size()) {
        return sql_error("XX000", std::format("table {}: its definition is not of its columns and CHECKs", t.name));
    }
    for (size_t i = 0; i < t.cols.size(); i++) {
        if (!t.cols[i].domain_default) t.cols[i].default_ = r.cols[i].default_;
        t.cols[i].generated = r.cols[i].generated;
    }
    for (size_t i = 0; i < t.checks.size(); i++) t.checks[i].expr = r.checks[i].expr;
    if (t.part_spec && r.part_spec) t.part_spec = r.part_spec;
    return {};
}

Expected<void> reread_domain_expressions(const lw::Object& def, const Catalog& c, UserType& u)
{
    UserType r;
    r.name = u.name;
    LOGOS_TRY_VOID(domain_from_def(def, c, r));
    if (r.checks.size() != u.checks.size()) return sql_error("XX000", std::format("domain {}: its definition is not of its CHECKs", u.name));
    u.default_ = r.default_;
    for (size_t i = 0; i < u.checks.size(); i++) u.checks[i].expr = r.checks[i].expr;
    return {};
}

Expected<void> reread_index_expressions(const lw::Object& def, const Table& t, const Catalog& c, Index& ix)
{
    Index r = ix;
    LOGOS_TRY_VOID(index_from_def(def, t, r, &c));
    ix.exprs = r.exprs;
    ix.where = r.where;
    return {};
}

namespace {

std::string expr_or_empty(ExprRef e) { return e ? expr_text(e) : std::string(); }

}   // namespace

// A table's places: each column's own DEFAULT and generated expression, each CHECK, the
// partition key (one place).
std::vector<std::string> expression_texts(const Table& t)
{
    std::vector<std::string> r;
    for (const auto& col: t.cols) {
        r.push_back(col.domain_default ? std::string() : expr_or_empty(col.default_));
        r.push_back(expr_or_empty(col.generated));
    }
    for (const auto& k: t.checks) r.push_back(expr_or_empty(k.expr));
    std::string pk;
    if (t.part_spec) {
        for (const auto& k: t.part_spec->keys) pk += expr_or_empty(k.expr) + '\x1e';
    }
    r.push_back(std::move(pk));
    return r;
}

void take_expression(Table& t, const Table& from, size_t place)
{
    const size_t cols = t.cols.size() * 2;
    if (place < cols) {
        auto& c = t.cols[place / 2];
        const auto& f = from.cols[place / 2];
        if (place % 2 == 0) {
            if (!c.domain_default) c.default_ = f.default_;
        }
        else {
            c.generated = f.generated;
        }
        return;
    }
    if (place < cols + t.checks.size()) {
        t.checks[place - cols].expr = from.checks[place - cols].expr;
        return;
    }
    if (from.part_spec) t.part_spec = from.part_spec;
}

// A domain's: its DEFAULT, each CHECK.
std::vector<std::string> expression_texts(const UserType& u)
{
    std::vector<std::string> r{expr_or_empty(u.default_)};
    for (const auto& k: u.checks) r.push_back(expr_or_empty(k.expr));
    return r;
}

void take_expression(UserType& u, const UserType& from, size_t place)
{
    if (place == 0) u.default_ = from.default_;
    else u.checks[place - 1].expr = from.checks[place - 1].expr;
}

// An index's: its predicate, each key's expression.
std::vector<std::string> expression_texts(const Index& ix)
{
    std::vector<std::string> r{expr_or_empty(ix.where)};
    for (const auto& e: ix.exprs) r.push_back(expr_or_empty(e));
    return r;
}

void take_expression(Index& ix, const Index& from, size_t place)
{
    if (place == 0) ix.where = from.where;
    else ix.exprs[place - 1] = from.exprs[place - 1];
}

std::string table_def_diff(const lw::Object& a, const lw::Object& b)
{
    auto x = ir::TableDef::view(a);
    auto y = ir::TableDef::view(b);
    if (!x || !y) return "not a table's definition";
    auto eq = [](const auto& p, const auto& q) {
        if (p.has_value() != q.has_value()) return false;
        return !p || same_view(*p, *q);
    };
    const auto xc = x->columns(), yc = y->columns();
    if (xc.size() != yc.size()) return std::format("columns: {} and {}", xc.size(), yc.size());
    for (uint64_t i = 0; i < xc.size(); i++) {
        const ir::ColumnDef p = xc[i], q = yc[i];
        if (lw::writ_equal(p.idl_map_.to_anyval(), q.idl_map_.to_anyval())) continue;
        std::string f = p.name() != q.name() ? "name" : p.attnum() != q.attnum() ? "attnum"
                      : !lw::writ_equal(p.ty().idl_map_.to_anyval(), q.ty().idl_map_.to_anyval()) ? "type"
                      : p.not_null() != q.not_null() ? "not null" : p.nn_name() != q.nn_name() ? "its NOT NULL's name"
                      : p.nn_merged() != q.nn_merged() ? "nn_merged" : !eq(p.default_(), q.default_()) ? "default"
                      : p.identity() != q.identity() ? "identity" : p.domain() != q.domain() ? "domain"
                      : p.domain_elem() != q.domain_elem() ? "domain_elem" : !eq(p.generated(), q.generated()) ? "generated"
                      : p.gen_kind() != q.gen_kind() ? "gen_kind" : p.gen_seq() != q.gen_seq() ? "gen_seq" : "own";
        return std::format("column {} ({}): {} (not null {} and {}, its name {} and {}, merged {} and {})", i, p.name(), f,
                           p.not_null().has_value(), q.not_null().has_value(), p.nn_name().value_or(""), q.nn_name().value_or(""),
                           p.nn_merged().has_value(), q.nn_merged().has_value());
    }
    if (x->natts() != y->natts()) return std::format("natts: {} and {}", x->natts(), y->natts());
    if (!eq(x->checks(), y->checks())) return "checks";
    if (!eq(x->keys(), y->keys())) return "keys";
    if (x->rls() != y->rls() || x->rls_force() != y->rls_force()) return "rls";
    if (x->unlogged() != y->unlogged()) return "unlogged";
    if (!eq(x->reloptions(), y->reloptions())) return "reloptions";
    if (!eq(x->part(), y->part())) return "partition key";
    if (!eq(x->bound(), y->bound())) return "partition bound";
    return lw::writ_equal(x->idl_map_.to_anyval(), y->idl_map_.to_anyval()) ? std::string() : std::string("(another field)");
}

Expected<lw::WritCtr> domain_def(const UserType& u, const Catalog& c, bool sources)
{
    auto src = [&](const ExprH& e) { return sources ? src_of(e) : std::nullopt; };
    if (u.kind != 'd') return sql_error("XX000", std::format("type {}: not a domain", u.name));
    LOGOS_TRY(auto doc, lw::WritCtr::make(256));
    const Scope s{nullptr, true, false, &c};
    Writer w(doc, s);
    LOGOS_TRY(auto d, ir::DomainDef::make(doc));
    LOGOS_TRY(auto base, col_type(doc, u.base, c, u.name));
    LOGOS_TRY_VOID(d.set_base(base));
    LOGOS_TRY(auto bn, w.type_ref(u.base_name));
    LOGOS_TRY_VOID(d.set_base_name(bn));
    if (u.parent) { LOGOS_TRY_VOID(d.set_parent(u.parent)); }
    LOGOS_TRY_VOID(d.set_not_null(flag(u.not_null)));
    if (u.default_) {
        LOGOS_TRY(auto e, w.expr(*u.default_));
        LOGOS_TRY_VOID(d.set_default(e));
        LOGOS_TRY_VOID(d.set_default_src(src(u.default_)));
    }
    LOGOS_TRY(auto checks, opt_seq<ir::CheckDef>(doc, u.checks.size()));
    for (const auto& k: u.checks) {
        if (!k.expr) return sql_error("XX000", std::format("domain {}: CHECK {} without its expression", u.name, k.name));
        LOGOS_TRY(auto x, ir::CheckDef::make(doc));
        LOGOS_TRY_VOID(x.set_name(k.name));
        LOGOS_TRY(auto e, w.expr(*k.expr));
        LOGOS_TRY_VOID(x.set_expr(e));
        LOGOS_TRY_VOID(x.set_not_valid(flag(!k.validated)));
        LOGOS_TRY_VOID(x.set_src(src(k.expr)));
        LOGOS_TRY_VOID(checks->push_back(x));
    }
    LOGOS_TRY_VOID(d.set_checks(checks));
    doc.set_root(d.idl_map_.to_anyval());
    return doc;
}

Expected<void> domain_from_def(const lw::Object& def, const Catalog& c, UserType& u)
{
    auto d = ir::DomainDef::view(def);
    if (!d) return sql_error("XX000", std::format("domain {}: its definition is not a domain's", u.name));
    const Scope s{nullptr, true, false, &c};
    u.kind = 'd';
    LOGOS_TRY(u.base, col_type_of(d->base(), c, u.name));
    u.base_name = Reader::type_name(d->base_name(), &c);
    u.parent = d->parent().value_or(0);
    u.not_null = d->not_null().has_value();
    u.default_ = nullptr;
    if (auto e = d->default_()) {
        LOGOS_TRY(u.default_, to_ast(*e, s));
        u.default_ = with_src(u.default_, d->default_src());
    }
    u.checks.clear();
    if (auto ks = d->checks()) {
        for (uint64_t i = 0; i < ks->size(); i++) {
            const ir::CheckDef x = (*ks)[i];
            UserType::Check k;
            k.name = x.name();
            LOGOS_TRY(k.expr, to_ast(x.expr(), s));
            k.expr = with_src(k.expr, x.src());
            k.validated = !x.not_valid();
            u.checks.push_back(std::move(k));
        }
    }
    return {};
}

std::string domain_def_diff(const lw::Object& a, const lw::Object& b)
{
    auto x = ir::DomainDef::view(a);
    auto y = ir::DomainDef::view(b);
    if (!x || !y) return "not a domain's definition";
    if (!same_view(x->base(), y->base())) return "base";
    if (!same_view(x->base_name(), y->base_name())) return "base_name";
    if (x->parent() != y->parent()) return "parent";
    if (x->not_null() != y->not_null()) return "not null";
    auto eq = [](const auto& p, const auto& q) {
        if (p.has_value() != q.has_value()) return false;
        return !p || same_view(*p, *q);
    };
    if (!eq(x->default_(), y->default_())) return "default";
    if (!eq(x->checks(), y->checks())) return "checks";
    return same_view(*x, *y) ? std::string() : std::string("(another field)");
}

Expected<Tree> when_tree(ExprRef when, const Table& t, const Catalog* c)
{
    return of(when, Scope{&t, false, true, c});
}

Expected<ExprH> when_ast(const ir::Expr& e, const Table& t, const Catalog* c)
{
    return to_ast(e, Scope{&t, false, true, c});
}

Expected<std::string> stored_text(ExprRef e)
{
    // pg_get_expr's form; what it does not print ("(...)"), as a query's is.
    if (auto r = expr_text(e); r.find("(...)") == std::string::npos) return r;
    return query_expr_sql(e);
}

Expected<lw::WritCtr> arg_defaults_of(const Function& f, const Catalog& c)
{
    if (std::ranges::none_of(f.args, [](const auto& a) { return bool(a.def_expr); })) return lw::WritCtr{};
    if (std::ranges::any_of(f.args, [](const auto& a) { return !a.def_sql.empty() && !a.def_expr; })) return lw::WritCtr{};
    Scope s;
    s.cat = &c;
    LOGOS_TRY(auto doc, lw::WritCtr::make(256));
    Writer w(doc, s);
    LOGOS_TRY(auto root, ir::ArgDefaults::make(doc));
    LOGOS_TRY(auto xs, Seq<ir::Expr>::make(doc, f.args.size()));
    for (const auto& a: f.args) {
        if (!a.def_expr) continue;
        auto x = w.expr(a.def_expr);
        if (!x && sqlstate(x.error()) == "0A000") return lw::WritCtr{};   // its text alone
        if (!x) return Unexpected(std::move(x.error()));
        LOGOS_TRY_VOID(xs.push_back(*x));
    }
    LOGOS_TRY_VOID(root.set_exprs(xs));
    doc.set_root(root.idl_map_.to_anyval());
    return doc;
}

Expected<bool> read_arg_defaults(const lw::WritCtr& doc, const Catalog& c, Function& f)
{
    auto d = ir::ArgDefaults::view(doc.root_object());
    if (!d) return sql_error("XX000", std::format("function {}: its defaults' document holds none", f.name));
    Scope s;
    s.cat = &c;
    const auto xs = d->exprs();
    uint64_t i = 0;
    bool changed = false;
    for (auto& a: f.args) {
        if (a.def_sql.empty()) continue;
        if (i >= xs.size()) return sql_error("XX000", std::format("function {}: fewer defaults in its tree", f.name));
        LOGOS_TRY(a.def_expr, to_ast(xs[i++], s));
        LOGOS_TRY(auto text, stored_text(*a.def_expr));
        if (text == a.def_sql) continue;
        a.def_sql = std::move(text);
        changed = true;
    }
    return changed;
}

bool same(ExprRef a, ExprRef b, const Scope& s)
{
    auto x = of(a, s);
    if (!x) return false;
    auto y = of(b, s);
    return y && equal(*x, *y);
}

bool same_set(const std::vector<Tree>& a, const std::vector<Tree>& b) noexcept
{
    auto within = [](const Tree& x, const std::vector<Tree>& in) {
        return std::ranges::any_of(in, [&](const Tree& y) { return equal(x, y); });
    };
    return std::ranges::all_of(a, [&](const Tree& x) { return within(x, b); })
           && std::ranges::all_of(b, [&](const Tree& y) { return within(y, a); });
}

Expected<void> check_round_trip([[maybe_unused]] ExprRef e, [[maybe_unused]] const Scope& s,
                                [[maybe_unused]] std::string_view what)
{
#ifndef NDEBUG
    auto t = of(e, s);
    if (!t) {
        // (A column there is not: the binder's error, which comes after this and has its place.)
        if (sqlstate(t.error()) == "0A000" || sqlstate(t.error()) == "42703") return {};
        return sql_error("XX000", std::format("L1: {}'s expression {} is not an L3 tree: {}", what, expr_sql_text(e), sql_message(t.error())));
    }
    LOGOS_TRY(auto back, to_ast(t->root(), s));
    // The whole row reads back as t.* (the table's name now), written so or t.
    const ExprH plain = rewrite(unqualified(borrowed(e)), [&](const ExprH& x) -> std::optional<ExprH> {
        if (!s.table || s.trigger || x->kind() != EK::column || x->star() || x->text() != s.table->name || s.table->find(x->text()) >= 0) return std::nullopt;
        ast::Expr v = node_value(*x, x.doc());
        v.star = true;
        return make_node(std::move(v));
    });
    const std::string want = expr_text(*plain), got = expr_text(*back);
    if (want != got) {
        return sql_error("XX000", std::format("L1: {}'s expression {} reads back from its L3 tree as {}", what, want, got));
    }
    LOGOS_TRY(auto again, of(*back, s));
    if (!equal(*t, again)) {
        return sql_error("XX000", std::format("L1: {}'s expression {} makes another L3 tree when read back", what, want));
    }
#endif
    return {};
}

Expected<void> check_table([[maybe_unused]] const Table& t)
{
#ifndef NDEBUG
    const Scope s{&t};
    for (const auto& c: t.cols) {
        if (c.default_ && !c.domain_default) { LOGOS_TRY_VOID(check_round_trip(*c.default_, s, std::format("{}.{}'s DEFAULT", t.name, c.name))); }
        if (c.generated) { LOGOS_TRY_VOID(check_round_trip(*c.generated, s, std::format("{}.{}'s generation", t.name, c.name))); }
    }
    for (const auto& k: t.checks) {
        if (k.expr) { LOGOS_TRY_VOID(check_round_trip(*k.expr, s, std::format("{}'s CHECK {}", t.name, k.name))); }
    }
    if (t.part_spec) {
        for (const auto& k: t.part_spec->keys) {
            if (k.expr) { LOGOS_TRY_VOID(check_round_trip(*k.expr, s, std::format("{}'s partition key", t.name))); }
        }
    }
#endif
    return {};
}

Expected<void> check_index([[maybe_unused]] const Table& t, [[maybe_unused]] const Index& ix)
{
#ifndef NDEBUG
    const Scope s{&t};
    for (const auto& x: ix.exprs) {
        if (x) { LOGOS_TRY_VOID(check_round_trip(*x, s, std::format("index {}'s key", ix.name))); }
    }
    if (ix.where) { LOGOS_TRY_VOID(check_round_trip(*ix.where, s, std::format("index {}'s predicate", ix.name))); }
#endif
    return {};
}

Expected<void> check_domain([[maybe_unused]] const UserType& u)
{
#ifndef NDEBUG
    const Scope s{nullptr, true};
    for (const auto& k: u.checks) {
        if (k.expr) { LOGOS_TRY_VOID(check_round_trip(*k.expr, s, std::format("domain {}'s CHECK {}", u.name, k.name))); }
    }
#endif
    return {};
}

std::string relation_whole_name(const Catalog& c, std::string_view text, const std::vector<uint64_t>* path)
{
    const auto rid = relation_rid(c, text, path);
    const auto name = rid ? relation_text(c, *rid) : std::nullopt;
    return name ? *name : std::string(text);
}

}   // namespace memoria::sql::l3
