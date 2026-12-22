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

#include <memoria/sql/parser.hpp>
#include <memoria/sql/collation.hpp>
#include <memoria/sql/range.hpp>

#include <logos/writ/semantics.hpp>

#include <algorithm>
#include <format>

namespace memoria::sql::l3 {

namespace lw = logos::writ;
using logos::idl::overloaded;
using logos::idl::Seq;
using ast::EK;

ir::Expr Tree::root() const noexcept
{
    auto e = ir::Expr::view(doc_.root_object());
    return e ? *e : ir::Expr{};
}

namespace {

std::optional<uint8_t> flag(bool b) noexcept { return b ? std::optional<uint8_t>(1) : std::nullopt; }
std::optional<std::string_view> text(const std::string& s) noexcept { return s.empty() ? std::nullopt : std::optional<std::string_view>(s); }

Unexpected not_held(std::string_view what)
{
    return sql_error("0A000", std::format("{} is not held by a stored expression (L3)", what));
}

// The writer: an AST into the document.
// S4b: references by identifiers. A name not qualified is looked up in public, then in
// the table's schema; one in both is not resolved (nor a temporary object): it stays a
// name, as before.
std::vector<uint64_t> lookup_schemas(const Catalog& c, const Table* t, std::string_view schema)
{
    std::vector<uint64_t> r;
    if (!schema.empty()) {
        if (auto it = c.schemas.find(schema); it != c.schemas.end()) r.push_back(it->second);
        return r;
    }
    if (auto it = c.schemas.find("public"); it != c.schemas.end()) r.push_back(it->second);
    if (t && t->schema && !temp_id(t->schema) && std::ranges::find(r, t->schema) == r.end()) r.push_back(t->schema);
    return r;
}

std::string schema_name_of(const Catalog& c, uint64_t oid)
{
    for (const auto& [n, o]: c.schemas) {
        if (o == oid) return n;
    }
    return {};
}

std::optional<uint64_t> relation_rid(const Catalog& c, std::string_view text, const Table* t)
{
    const auto parts = name_parts(text);
    if (parts.empty() || parts.size() > 2) return std::nullopt;
    std::optional<uint64_t> r;
    for (uint64_t sc: lookup_schemas(c, t, parts.size() == 2 ? std::string_view(parts[0]) : std::string_view())) {
        const auto key = rel_key(sc, parts.back());
        uint64_t rid = 0;
        if (auto x = c.tables.find(key); x != c.tables.end()) rid = x->second->oid;
        else if (auto v = c.views.find(key); v != c.views.end()) rid = v->second.oid;
        else if (auto q = c.sequences.find(key); q != c.sequences.end()) rid = q->second->oid;
        else if (auto i = c.indexes.find(key); i != c.indexes.end()) rid = i->second.oid;
        if (!rid) continue;
        if (r || temp_id(rid)) return std::nullopt;
        r = rid;
    }
    return r;
}

// A relation's name as PostgreSQL's regclass output shows it on the default path: bare
// in public, else qualified.
std::optional<std::string> relation_text(const Catalog& c, uint64_t rid)
{
    auto shown = [&](uint64_t schema, const std::string& name) {
        const auto sn = schema_name_of(c, schema);
        return sn.empty() || sn == "public" ? sql_ident(name) : sql_ident(sn) + "." + sql_ident(name);
    };
    for (const auto& [k, x]: c.tables) if (x->oid == rid) return shown(x->schema, x->name);
    for (const auto& [k, v]: c.views) if (v.oid == rid) return shown(v.schema, v.name);
    for (const auto& [k, q]: c.sequences) if (q->oid == rid) return shown(q->schema, q->name);
    for (const auto& [k, i]: c.indexes) if (i.oid == rid) return shown(i.schema, i.name);
    return std::nullopt;
}

std::optional<std::pair<uint64_t, uint8_t>> user_type_rid(const Catalog& c, const ast::TypeName& tn, const Table* t)
{
    std::string_view name = tn.name;
    uint8_t dims = 0;
    while (name.ends_with("[]")) {
        name.remove_suffix(2);
        dims++;
    }
    ast::TypeName base;
    base.name = std::string(name);
    if (type_named(base, nullptr)) return std::nullopt;   // a built-in's
    std::string_view schema;
    if (const auto dot = name.rfind('.'); dot != std::string_view::npos) {
        schema = name.substr(0, dot);
        name = name.substr(dot + 1);
    }
    std::optional<uint64_t> r;
    for (uint64_t sc: lookup_schemas(c, t, schema)) {
        auto it = c.types.find(rel_key(sc, name));
        if (it == c.types.end() || it->second->name != name) continue;
        if (r || temp_id(it->second->oid)) return std::nullopt;
        r = it->second->oid;
    }
    if (!r) return std::nullopt;
    return std::pair{*r, dims};
}

std::optional<std::string> user_type_text(const Catalog& c, uint64_t rid, uint8_t dims)
{
    for (const auto& [k, u]: c.types) {
        if (u->oid != rid) continue;
        std::string r = u->shown.empty() ? u->name : u->shown;
        for (uint8_t i = 0; i < dims; i++) r += "[]";
        return r;
    }
    return std::nullopt;
}

// The user function a call names: one of its name and number of arguments, with no
// DEFAULTs and no VARIADIC; a name PostgreSQL has a built-in of only when qualified
// (the binder tries the built-in first).
std::optional<uint64_t> user_function_rid(const Catalog& c, const ast::Expr& e, const Table* t)
{
    if (!e.arg_names.empty() || e.variadic >= 0 || e.star || e.distinct) return std::nullopt;
    std::string_view schema, name = e.op;
    if (const auto dot = name.rfind('.'); dot != std::string_view::npos) {
        schema = name.substr(0, dot);
        name = name.substr(dot + 1);
    }
    if (schema == "pg_catalog" || (schema.empty() && pg_builtin_function_named(name))) return std::nullopt;
    const auto schemas = lookup_schemas(c, t, schema);
    std::optional<uint64_t> r;
    for (const auto& [rid, f]: c.functions) {
        if (f->kind != 'f' || f->name != name || std::ranges::find(schemas, f->schema) == schemas.end()) continue;
        const auto args = f->call_args();
        if (args.size() != e.args.size()) continue;
        if (std::ranges::any_of(args, [](const Function::Arg* a) { return !a->def_sql.empty() || a->mode == 'v' || a->poly; })) return std::nullopt;
        if (r || temp_id(rid)) return std::nullopt;
        r = rid;
    }
    return r;
}

std::optional<std::string> function_text(const Catalog& c, uint64_t rid)
{
    auto it = c.functions.find(rid);
    if (it == c.functions.end()) return std::nullopt;
    const auto sn = schema_name_of(c, it->second->schema);
    return sn.empty() || sn == "public" ? it->second->name : sn + "." + it->second->name;
}

class Writer {
public:
    Expected<ir::TypeRef> type_ref(const ast::TypeName& t) { return type(t); }
    Writer(lw::WritCtr& doc, const Scope& s): doc_(doc), s_(s) {}

    Expected<ir::Expr> expr(const ast::Expr& e)
    {
        switch (e.kind) {
            case EK::literal: {
                LOGOS_TRY(auto n, ir::Lit::make(doc_));
                LOGOS_TRY_VOID(n.set_kind(uint8_t(e.lit)));
                LOGOS_TRY_VOID(n.set_text(text(e.text)));
                return ir::Expr(n);
            }
            case EK::column: return column(e);
            case EK::unary: {
                LOGOS_TRY(auto n, ir::Unary::make(doc_));
                LOGOS_TRY_VOID(n.set_op(e.op));
                LOGOS_TRY(auto a, arg(e, 0));
                LOGOS_TRY_VOID(n.set_arg(a));
                return ir::Expr(n);
            }
            case EK::binary: {
                LOGOS_TRY(auto n, ir::Binary::make(doc_));
                LOGOS_TRY_VOID(n.set_op(e.op));
                LOGOS_TRY(auto l, arg(e, 0));
                LOGOS_TRY(auto r, arg(e, 1));
                LOGOS_TRY_VOID(n.set_lhs(l));
                LOGOS_TRY_VOID(n.set_rhs(r));
                return ir::Expr(n);
            }
            case EK::func: {
                if (e.over) return not_held("a window function");
                if (e.filter || !e.agg_order.empty()) return not_held("an aggregate's FILTER or ORDER BY");
                LOGOS_TRY(auto n, ir::Func::make(doc_));
                LOGOS_TRY_VOID(n.set_name(e.op));
                LOGOS_TRY(auto as, list(e.args, 0));
                LOGOS_TRY_VOID(n.set_args(as));
                LOGOS_TRY_VOID(n.set_distinct(flag(e.distinct)));
                LOGOS_TRY_VOID(n.set_star(flag(e.star)));
                if (!e.arg_names.empty()) {
                    LOGOS_TRY(auto ns, names(e.arg_names));
                    LOGOS_TRY_VOID(n.set_arg_names(ns));
                }
                if (e.variadic >= 0) { LOGOS_TRY_VOID(n.set_variadic(int32_t(e.variadic))); }
                if (s_.cat) {
                    if (auto rid = user_function_rid(*s_.cat, e, s_.table)) { LOGOS_TRY_VOID(n.set_fn_rid(*rid)); }
                }
                return ir::Expr(n);
            }
            case EK::case_: {
                LOGOS_TRY(auto n, ir::Case::make(doc_));
                if (!e.args.empty() && e.args[0]) {
                    LOGOS_TRY(auto o, expr(*e.args[0]));
                    LOGOS_TRY_VOID(n.set_operand(o));
                }
                LOGOS_TRY(auto ws, list(e.args, 1));
                LOGOS_TRY_VOID(n.set_whens(ws));
                if (e.else_) {
                    LOGOS_TRY(auto x, expr(*e.else_));
                    LOGOS_TRY_VOID(n.set_otherwise(x));
                }
                return ir::Expr(n);
            }
            case EK::cast: {
                LOGOS_TRY(auto n, ir::Cast::make(doc_));
                const ast::Expr* x = e.args.empty() ? nullptr : e.args[0].get();
                if (s_.cat && x && x->kind == EK::literal && x->lit == ast::Lit::string && e.type.name == "regclass") {
                    // S4b: 'name'::regclass, the relation by its RID.
                    LOGOS_TRY(auto l, ir::Lit::make(doc_));
                    LOGOS_TRY_VOID(l.set_kind(uint8_t(x->lit)));
                    LOGOS_TRY_VOID(l.set_text(text(x->text)));
                    if (auto rid = relation_rid(*s_.cat, x->text, s_.table)) { LOGOS_TRY_VOID(l.set_rel(*rid)); }
                    LOGOS_TRY_VOID(n.set_arg(ir::Expr(l)));
                    LOGOS_TRY(auto t, type(e.type));
                    LOGOS_TRY_VOID(n.set_ty(t));
                    return ir::Expr(n);
                }
                LOGOS_TRY(auto a, arg(e, 0));
                LOGOS_TRY_VOID(n.set_arg(a));
                LOGOS_TRY(auto t, type(e.type));
                LOGOS_TRY_VOID(n.set_ty(t));
                return ir::Expr(n);
            }
            case EK::is: {
                LOGOS_TRY(auto n, ir::Is::make(doc_));
                LOGOS_TRY(auto a, arg(e, 0));
                LOGOS_TRY_VOID(n.set_arg(a));
                LOGOS_TRY_VOID(n.set_what(e.op));
                if (e.args.size() > 1 && e.args[1]) {
                    LOGOS_TRY(auto r, expr(*e.args[1]));
                    LOGOS_TRY_VOID(n.set_rhs(r));
                }
                LOGOS_TRY_VOID(n.set_negated(flag(e.negated)));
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
                LOGOS_TRY_VOID(n.set_negated(flag(e.negated)));
                LOGOS_TRY_VOID(n.set_symmetric(flag(e.symmetric)));
                return ir::Expr(n);
            }
            case EK::in_list: {
                LOGOS_TRY(auto n, ir::InList::make(doc_));
                LOGOS_TRY(auto a, arg(e, 0));
                LOGOS_TRY_VOID(n.set_arg(a));
                LOGOS_TRY(auto xs, list(e.args, 1));
                LOGOS_TRY_VOID(n.set_items(xs));
                LOGOS_TRY_VOID(n.set_negated(flag(e.negated)));
                return ir::Expr(n);
            }
            case EK::like: {
                LOGOS_TRY(auto n, ir::Like::make(doc_));
                LOGOS_TRY_VOID(n.set_op(e.op));
                LOGOS_TRY(auto a, arg(e, 0));
                LOGOS_TRY(auto p, arg(e, 1));
                LOGOS_TRY_VOID(n.set_arg(a));
                LOGOS_TRY_VOID(n.set_pattern(p));
                if (e.args.size() > 2 && e.args[2]) {
                    LOGOS_TRY(auto x, expr(*e.args[2]));
                    LOGOS_TRY_VOID(n.set_escape(x));
                }
                LOGOS_TRY_VOID(n.set_negated(flag(e.negated)));
                return ir::Expr(n);
            }
            case EK::row: {
                LOGOS_TRY(auto n, ir::Row::make(doc_));
                LOGOS_TRY(auto xs, list(e.args, 0));
                LOGOS_TRY_VOID(n.set_items(xs));
                return ir::Expr(n);
            }
            case EK::array: {
                if (e.query) return not_held("ARRAY(subquery)");
                LOGOS_TRY(auto n, ir::Array::make(doc_));
                LOGOS_TRY(auto xs, list(e.args, 0));
                LOGOS_TRY_VOID(n.set_items(xs));
                return ir::Expr(n);
            }
            case EK::subscript: {
                LOGOS_TRY(auto n, ir::Subscript::make(doc_));
                LOGOS_TRY(auto a, arg(e, 0));
                LOGOS_TRY_VOID(n.set_arg(a));
                if (e.args.size() > 1 && e.args[1]) {
                    LOGOS_TRY(auto lo, expr(*e.args[1]));
                    LOGOS_TRY_VOID(n.set_lo(lo));
                }
                if (e.args.size() > 2 && e.args[2]) {
                    LOGOS_TRY(auto hi, expr(*e.args[2]));
                    LOGOS_TRY_VOID(n.set_hi(hi));
                }
                LOGOS_TRY_VOID(n.set_slice(flag(e.star)));
                LOGOS_TRY_VOID(n.set_parens(flag(e.parens)));
                return ir::Expr(n);
            }
            case EK::any_array: {
                LOGOS_TRY(auto n, ir::AnyArray::make(doc_));
                LOGOS_TRY_VOID(n.set_op(e.op));
                LOGOS_TRY(auto l, arg(e, 0));
                LOGOS_TRY(auto r, arg(e, 1));
                LOGOS_TRY_VOID(n.set_lhs(l));
                LOGOS_TRY_VOID(n.set_rhs(r));
                LOGOS_TRY_VOID(n.set_all(flag(e.text == "all")));
                return ir::Expr(n);
            }
            case EK::field: {
                LOGOS_TRY(auto n, ir::Field::make(doc_));
                LOGOS_TRY(auto a, arg(e, 0));
                LOGOS_TRY_VOID(n.set_arg(a));
                LOGOS_TRY_VOID(n.set_name(e.text));
                return ir::Expr(n);
            }
            case EK::collate: {
                LOGOS_TRY(auto n, ir::Collate::make(doc_));
                LOGOS_TRY(auto a, arg(e, 0));
                LOGOS_TRY_VOID(n.set_arg(a));
                LOGOS_TRY_VOID(n.set_name(e.text));
                return ir::Expr(n);
            }
            case EK::json_ctor:
            case EK::is_json: return json(e);
            case EK::param: return not_held("a parameter");
            case EK::in_query:
            case EK::exists:
            case EK::subquery: return not_held("a subquery");
            case EK::default_: return not_held("DEFAULT");
        }
        return not_held("an expression of this kind");
    }

private:
    Expected<ir::Expr> arg(const ast::Expr& e, size_t i)
    {
        if (i >= e.args.size() || !e.args[i]) return sql_error("XX000", "an L3 expression's operand is missing");
        return expr(*e.args[i]);
    }

    Expected<Seq<ir::Expr>> list(const std::vector<ast::ExprP>& xs, size_t from)
    {
        LOGOS_TRY(auto r, Seq<ir::Expr>::make(doc_, std::max<size_t>(1, xs.size() - std::min(from, xs.size()))));
        for (size_t i = from; i < xs.size(); i++) {
            if (!xs[i]) return sql_error("XX000", "an L3 expression's list item is missing");
            LOGOS_TRY(auto x, expr(*xs[i]));
            LOGOS_TRY_VOID(r.push_back(x));
        }
        return r;
    }

    Expected<Seq<ir::Name>> names(const std::vector<std::string>& xs)
    {
        LOGOS_TRY(auto r, Seq<ir::Name>::make(doc_, xs.size()));
        for (const auto& x: xs) {
            LOGOS_TRY(auto n, ir::Name::make(doc_));
            LOGOS_TRY_VOID(n.set_text(x));
            LOGOS_TRY_VOID(r.push_back(n));
        }
        return r;
    }

    Expected<ir::TypeRef> type(const ast::TypeName& t)
    {
        LOGOS_TRY(auto n, ir::TypeRef::make(doc_));
        LOGOS_TRY_VOID(n.set_name(t.name));
        if (t.m1 >= 0) { LOGOS_TRY_VOID(n.set_m1(t.m1)); }
        if (t.m2 != ast::NoMod) { LOGOS_TRY_VOID(n.set_m2(t.m2)); }
        LOGOS_TRY_VOID(n.set_collation(text(t.collation)));
        if (s_.cat) {
            if (auto u = user_type_rid(*s_.cat, t, s_.table)) {
                LOGOS_TRY_VOID(n.set_user(u->first));
                if (u->second) { LOGOS_TRY_VOID(n.set_dims(u->second)); }
            }
        }
        return n;
    }

    Expected<ir::Expr> column(const ast::Expr& e)
    {
        if (e.star) return not_held("a whole-row reference");
        if (s_.trigger) return trigger_column(e);
        if (s_.domain) {
            if (!e.qual.empty() || e.text != "value") return sql_error("42703", std::format("column \"{}\" does not exist", e.text));
            LOGOS_TRY(auto n, ir::ColRef::make(doc_));
            LOGOS_TRY_VOID(n.set_attnum(0));
            return ir::Expr(n);
        }
        // A qualifier names the one table in scope (the binder refused another): the
        // table's name then, which a rename does not rewrite.
        const Table& t = *s_.table;
        for (size_t i = 0; i < t.cols.size(); i++) {
            if (t.cols[i].name != e.text) continue;
            LOGOS_TRY(auto n, ir::ColRef::make(doc_));
            LOGOS_TRY_VOID(n.set_attnum(attnum_of(t, i)));
            return ir::Expr(n);
        }
        return sql_error("42703", std::format("column \"{}\" does not exist", e.text));
    }

    // NEW.x, OLD.x: the table's column x of that row; NEW, OLD: the row.
    Expected<ir::Expr> trigger_column(const ast::Expr& e)
    {
        auto side_of = [](std::string_view q) -> uint8_t { return q == "new" ? 1 : q == "old" ? 2 : 0; };
        LOGOS_TRY(auto n, ir::ColRef::make(doc_));
        if (e.qual.empty()) {
            const uint8_t side = side_of(e.text);
            if (!side) return not_held("a WHEN's column of no row");
            LOGOS_TRY_VOID(n.set_attnum(0));
            LOGOS_TRY_VOID(n.set_side(side));
            return ir::Expr(n);
        }
        const uint8_t side = side_of(e.qual);
        if (!side) return not_held("a WHEN's column of no row");
        const Table& t = *s_.table;
        for (size_t i = 0; i < t.cols.size(); i++) {
            if (t.cols[i].name != e.text) continue;
            LOGOS_TRY_VOID(n.set_attnum(attnum_of(t, i)));
            LOGOS_TRY_VOID(n.set_side(side));
            return ir::Expr(n);
        }
        return sql_error("42703", std::format("column \"{}\" does not exist", e.text));
    }

    Expected<std::optional<ir::JsonFormat>> format(const ast::JsonFormat& f)
    {
        if (!f.json && f.encoding.empty()) return std::optional<ir::JsonFormat>{};
        LOGOS_TRY(auto n, ir::JsonFormat::make(doc_));
        LOGOS_TRY_VOID(n.set_json(flag(f.json)));
        LOGOS_TRY_VOID(n.set_encoding(text(f.encoding)));
        return std::optional<ir::JsonFormat>(n);
    }

    Expected<std::optional<ir::JsonBehavior>> behavior(const ast::JsonClause::Behavior& b)
    {
        if (b.kind.empty()) return std::optional<ir::JsonBehavior>{};
        LOGOS_TRY(auto n, ir::JsonBehavior::make(doc_));
        LOGOS_TRY_VOID(n.set_kind(b.kind));
        if (b.def >= 0) { LOGOS_TRY_VOID(n.set_def(int32_t(b.def))); }
        return std::optional<ir::JsonBehavior>(n);
    }

    Expected<ir::Expr> json(const ast::Expr& e)
    {
        if (e.query) return not_held("JSON_ARRAY(subquery)");
        if (e.filter || e.over || !e.agg_order.empty()) return not_held("a SQL/JSON aggregate");
        if (!e.json) return sql_error("XX000", "an SQL/JSON expression without its clauses");
        const auto& j = *e.json;
        LOGOS_TRY(auto n, ir::Json::make(doc_));
        LOGOS_TRY_VOID(n.set_is_json(flag(e.kind == EK::is_json)));
        LOGOS_TRY_VOID(n.set_form(j.form));
        LOGOS_TRY(auto as, list(e.args, 0));
        LOGOS_TRY_VOID(n.set_args(as));
        LOGOS_TRY_VOID(n.set_negated(flag(e.negated)));
        bool any_format = false;
        for (const auto& f: j.formats) any_format = any_format || f.json || !f.encoding.empty();
        if (any_format) {
            LOGOS_TRY(auto fs, Seq<ir::JsonFormat>::make(doc_, j.formats.size()));
            for (const auto& f: j.formats) {
                LOGOS_TRY(auto x, ir::JsonFormat::make(doc_));
                LOGOS_TRY_VOID(x.set_json(flag(f.json)));
                LOGOS_TRY_VOID(x.set_encoding(text(f.encoding)));
                LOGOS_TRY_VOID(fs.push_back(x));
            }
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
        return ir::Expr(n);
    }

    lw::WritCtr& doc_;
    const Scope& s_;
};

// The reader: a tree into an AST.
class Reader {
public:
    static ast::TypeName type_name(const ir::TypeRef& t, const Catalog* c) { return type(t, c); }
    explicit Reader(const Scope& s): s_(s) {}

    Expected<ast::ExprP> expr(const ir::Expr& x)
    {
        if (!x) return sql_error("XX000", "an L3 tree holds a node of no expression's schema");
        auto e = std::make_shared<ast::Expr>();
        LOGOS_TRY_VOID(x.visit(overloaded{
            [&](const ir::Lit& n) -> Expected<void> {
                e->kind = EK::literal;
                e->lit = ast::Lit(n.kind());
                if (auto t = n.text()) e->text = std::string(*t);
                if (auto rid = n.rel(); rid && s_.cat) {
                    if (auto x = relation_text(*s_.cat, *rid)) e->text = std::move(*x);   // S4b: its name now
                }
                return {};
            },
            [&](const ir::ColRef& n) -> Expected<void> {
                e->kind = EK::column;
                if (auto side = n.side()) {
                    const std::string row = *side == 2 ? "old" : "new";
                    if (n.attnum() == 0) {
                        e->text = row;
                        return {};
                    }
                    e->qual = row;
                }
                if (s_.domain) {
                    e->text = "value";
                    return {};
                }
                const int i = column_at(*s_.table, int16_t(n.attnum()));
                if (i < 0) return sql_error("XX000", std::format("an L3 tree names attnum {}, a column {} does not have", n.attnum(), s_.table->name));
                e->text = s_.table->cols[size_t(i)].name;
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
                if (auto rid = n.fn_rid(); rid && s_.cat) {
                    if (auto x = function_text(*s_.cat, *rid)) e->op = std::move(*x);   // S4b: its name now
                }
                LOGOS_TRY_VOID(push_all(*e, n.args()));
                e->distinct = n.distinct().has_value();
                e->star = n.star().has_value();
                if (auto ns = n.arg_names()) {
                    for (uint64_t i = 0; i < ns->size(); i++) e->arg_names.emplace_back((*ns)[i].text());
                    e->arg_name_pos.assign(e->arg_names.size(), 0);
                }
                if (auto v = n.variadic()) e->variadic = *v;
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
                return push_all(*e, n.items());
            },
            [&](const ir::Array& n) -> Expected<void> {
                e->kind = EK::array;
                return push_all(*e, n.items());
            },
            [&](const ir::Subscript& n) -> Expected<void> {
                e->kind = EK::subscript;
                LOGOS_TRY_VOID(push(*e, n.arg()));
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
                return push(*e, n.arg());
            },
            [&](const ir::Collate& n) -> Expected<void> {
                e->kind = EK::collate;
                e->text = std::string(n.name());
                return push(*e, n.arg());
            },
            [&](const ir::Json& n) -> Expected<void> { return json(*e, n); },
        }));
        return e;
    }

private:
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

    static ast::TypeName type(const ir::TypeRef& t, const Catalog* c)
    {
        ast::TypeName r;
        r.name = std::string(t.name());
        if (auto rid = t.user(); rid && c) {
            if (auto x = user_type_text(*c, *rid, t.dims().value_or(0))) r.name = std::move(*x);   // S4b: its name now
        }
        if (auto m = t.m1()) r.m1 = *m;
        if (auto m = t.m2()) r.m2 = *m;
        if (auto c = t.collation()) r.collation = std::string(*c);
        return r;
    }

    static ast::JsonFormat format(const std::optional<ir::JsonFormat>& f)
    {
        ast::JsonFormat r;
        if (!f) return r;
        r.json = f->json().has_value();
        if (auto x = f->encoding()) r.encoding = std::string(*x);
        return r;
    }

    static ast::JsonClause::Behavior behavior(const std::optional<ir::JsonBehavior>& b)
    {
        ast::JsonClause::Behavior r;
        if (!b) return r;
        r.kind = std::string(b->kind());
        if (auto d = b->def()) r.def = *d;
        return r;
    }

    Expected<void> json(ast::Expr& e, const ir::Json& n)
    {
        e.kind = n.is_json() ? EK::is_json : EK::json_ctor;
        e.negated = n.negated().has_value();
        LOGOS_TRY_VOID(push_all(e, n.args()));
        auto j = std::make_shared<ast::JsonClause>();
        j->form = std::string(n.form());
        if (auto fs = n.formats()) {
            for (uint64_t i = 0; i < fs->size(); i++) j->formats.push_back(format((*fs)[i]));
        }
        j->format = format(n.format());
        if (auto x = n.absent()) j->absent = int8_t(*x);
        if (auto x = n.unique()) j->unique = int8_t(*x);
        if (auto t = n.returning()) {
            j->returning = true;
            j->ret = type(*t, s_.cat);
        }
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
};

// e with the table's qualifiers of its columns dropped (what a tree keeps), for L1.
void unqualify(ast::Expr& e)
{
    if (e.kind == EK::column) e.qual.clear();
    for (auto& a: e.args) {
        if (a) unqualify(*a);
    }
    if (e.else_) unqualify(*e.else_);
}

}   // namespace

Expected<Tree> of(const ast::Expr& e, const Scope& s)
{
    LOGOS_TRY(auto doc, lw::WritCtr::make(256));
    Writer w(doc, s);
    LOGOS_TRY(auto root, w.expr(e));
    doc.set_root(root.idl_map().to_anyval());
    return Tree(std::move(doc));
}

Expected<ast::ExprP> to_ast(const ir::Expr& e, const Scope& s)
{
    return Reader(s).expr(e);
}

bool equal(const Tree& a, const Tree& b) noexcept
{
    return lw::writ_equal(a.root_value(), b.root_value());
}

uint64_t hash(const Tree& t) noexcept
{
    return lw::writ_hash(t.root_value());
}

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
        const ast::Expr* e = i < ix.exprs.size() ? ix.exprs[i].get() : nullptr;
        if (e) {
            LOGOS_TRY(auto x, w.expr(*e));
            LOGOS_TRY_VOID(k.set_expr(x));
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
            ix.exprs.push_back(std::move(e));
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
    if (r.type_id() > uint8_t(TypeId::xid) || r.elem().value_or(0) > uint8_t(TypeId::xid)) {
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

Expected<lw::WritCtr> table_def(const Table& t, const Catalog& c)
{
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
        }
        if (col.identity) { LOGOS_TRY_VOID(x.set_identity(uint8_t(col.identity))); }
        if (col.domain) { LOGOS_TRY_VOID(x.set_domain(col.domain)); }
        if (col.domain_elem) { LOGOS_TRY_VOID(x.set_domain_elem(col.domain_elem)); }
        if (col.generated) {
            LOGOS_TRY(auto e, w.expr(*col.generated));
            LOGOS_TRY_VOID(x.set_generated(e));
        }
        if (col.gen_kind) { LOGOS_TRY_VOID(x.set_gen_kind(uint8_t(col.gen_kind))); }
        if (col.gen_seq) { LOGOS_TRY_VOID(x.set_gen_seq(col.gen_seq)); }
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
    doc.set_root(d.idl_map_.to_anyval());
    return doc;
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
        t.cols.push_back(std::move(col));
    }
    t.natts = int16_t(d->natts());
    const Scope s{&t, false, false, &c};
    for (uint64_t i = 0; i < cols.size(); i++) {
        const ir::ColumnDef x = cols[i];
        Column& col = t.cols[i];
        if (auto e = x.default_()) {
            LOGOS_TRY(col.default_, to_ast(*e, s));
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
        }
    }
    t.checks.clear();
    if (auto ks = d->checks()) {
        for (uint64_t i = 0; i < ks->size(); i++) {
            const ir::CheckDef x = (*ks)[i];
            Table::Check k;
            k.name = x.name();
            LOGOS_TRY(k.expr, to_ast(x.expr(), s));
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
        auto ps = std::make_shared<ast::PartSpecDef>();
        ps->strategy = p->strategy();
        const auto keys = p->keys();
        for (uint64_t i = 0; i < keys.size(); i++) {
            const ir::PartKey x = keys[i];
            ast::PartKeyDef k;
            if (auto e = x.expr()) {
                LOGOS_TRY(k.expr, to_ast(*e, s));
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

std::string expr_or_empty(const ast::ExprP& e) { return e ? expr_sql_text(*e) : std::string(); }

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
                      : p.gen_kind() != q.gen_kind() ? "gen_kind" : "gen_seq";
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
    return lw::writ_equal(x->idl_map_.to_anyval(), y->idl_map_.to_anyval()) ? std::string() : std::string("(another field)");
}

Expected<lw::WritCtr> domain_def(const UserType& u, const Catalog& c)
{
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
    }
    LOGOS_TRY(auto checks, opt_seq<ir::CheckDef>(doc, u.checks.size()));
    for (const auto& k: u.checks) {
        if (!k.expr) return sql_error("XX000", std::format("domain {}: CHECK {} without its expression", u.name, k.name));
        LOGOS_TRY(auto x, ir::CheckDef::make(doc));
        LOGOS_TRY_VOID(x.set_name(k.name));
        LOGOS_TRY(auto e, w.expr(*k.expr));
        LOGOS_TRY_VOID(x.set_expr(e));
        LOGOS_TRY_VOID(x.set_not_valid(flag(!k.validated)));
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
    }
    u.checks.clear();
    if (auto ks = d->checks()) {
        for (uint64_t i = 0; i < ks->size(); i++) {
            const ir::CheckDef x = (*ks)[i];
            UserType::Check k;
            k.name = x.name();
            LOGOS_TRY(k.expr, to_ast(x.expr(), s));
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

Expected<Tree> when_tree(std::string_view when, const Table& t, const Catalog* c)
{
    LOGOS_TRY(auto stmts, parse_sql("SELECT " + std::string(when)));
    if (stmts.size() != 1 || !stmts[0]->query || stmts[0]->query->items.size() != 1 || !stmts[0]->query->items[0].expr) {
        return sql_error("XX000", std::format("a trigger's WHEN is not one expression: {}", when));
    }
    return of(*stmts[0]->query->items[0].expr, Scope{&t, false, true, c});
}

Expected<std::string> when_text(const ir::Expr& e, const Table& t, const Catalog* c)
{
    LOGOS_TRY(auto a, to_ast(e, Scope{&t, false, true, c}));
    return expr_sql_text(*a);
}

bool same(const ast::Expr& a, const ast::Expr& b, const Scope& s)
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

Expected<void> check_round_trip([[maybe_unused]] const ast::Expr& e, [[maybe_unused]] const Scope& s,
                                [[maybe_unused]] std::string_view what)
{
#ifndef NDEBUG
    auto t = of(e, s);
    if (!t) {
        if (sqlstate(t.error()) == "0A000") return {};
        return sql_error("XX000", std::format("L1: {}'s expression {} is not an L3 tree: {}", what, expr_sql_text(e), sql_message(t.error())));
    }
    LOGOS_TRY(auto back, to_ast(t->root(), s));
    auto plain = clone_expr(std::make_shared<ast::Expr>(e));
    unqualify(*plain);
    const std::string want = expr_sql_text(*plain), got = expr_sql_text(*back);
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

}   // namespace memoria::sql::l3
