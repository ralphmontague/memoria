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

// S8 (docs/sql-stored-expressions-design.md): the names of a stored expression mean the
// same under any search path.

#include "stored_names.hpp"
#include "l3.hpp"
#include "../front/front.hpp"
#include "../ir/l2_write.hpp"

#include <memoria/sql/parser.hpp>

#include <algorithm>
#include <format>
#include <optional>

namespace memoria::sql {

namespace {

class Schemas {
public:
    Schemas(StoreAccess& st, const ExprH& root, const BindStored& bind): st_(st), root_(root), bind_(bind) {}

    ExprH expr(const ExprH& e)
    {
        return rewrite(e, [this](const ExprH& x) { return node(x); });
    }

private:
    // x with what it names itself qualified, its operands' too; none: nothing of its own.
    std::optional<ExprH> node(const ExprH& x)
    {
        switch (x->kind()) {
            case EK::func: {
                if (auto lit = sequence_name(*x)) {
                    if (auto n = relation(lit->text())) {
                        ast::Expr v = open(x);
                        v.args[0] = regclass(*n);
                        return make_node(std::move(v));
                    }
                }
                auto f = function(*x);
                if (!f) return std::nullopt;
                ast::Expr v = open(x);
                v.op = std::move(f->name);
                v.fn_rid = f->rid;
                return make_node(std::move(v));
            }
            case EK::field: {   // S10
                if (x->of() || x->star() || x->args().empty() || !x->args()[0]) return std::nullopt;
                const ExprRef a = x->args()[0];
                bind();
                if (const auto it = rec_.nodes.find(x->id()); it != rec_.nodes.end() && it->second.kind == Resolution::K::column) {
                    // (t).a, (NEW).a of a whole row: the column.
                    ast::Expr v;
                    v.kind = EK::column;
                    v.pos = x->pos();
                    v.text = std::string(x->text());
                    if (a.text() == "new" || a.text() == "old") v.qual = std::string(a.text());
                    return make_node(std::move(v));
                }
                const uint64_t of = l3::field_owner(st_.catalog().cat(), rec_, a.id());
                if (!of) return std::nullopt;
                ast::Expr v = open(x);
                v.of = of;
                return make_node(std::move(v));
            }
            case EK::cast: {
                const ExprRef a = x->args().empty() ? ExprRef() : x->args()[0];
                if (x->type().name == "regclass" && a && a.kind() == EK::literal && a.lit() == Lit::string) {
                    auto n = relation(a.text());
                    if (!n) return std::nullopt;
                    ast::Expr v = open(x);
                    v.args[0] = literal(*n);
                    return make_node(std::move(v));
                }
                auto n = type(x->type().name);
                if (!n) return std::nullopt;
                ast::Expr v = open(x);
                v.type.name = std::move(*n);
                return make_node(std::move(v));
            }
            case EK::json_ctor: {   // RETURNING's type
                const auto j = x->json();
                auto n = j && j->returning ? type(j->ret.name) : std::nullopt;
                if (!n) return std::nullopt;
                ast::Expr v = open(x);
                v.json = std::make_shared<JsonClause>(*j);
                v.json->ret.name = std::move(*n);
                return make_node(std::move(v));
            }
            default: return std::nullopt;
        }
    }

    // x's node for writing, its operands done.
    ast::Expr open(const ExprH& x)
    {
        ast::Expr v = node_value(*x, x.doc());
        for (auto& a: v.args) a = expr(a);
        v.else_ = expr(v.else_);
        v.filter = expr(v.filter);
        return v;
    }

    static ExprH literal(std::string text)
    {
        ast::Expr v;
        v.kind = EK::literal;
        v.lit = Lit::string;
        v.text = std::move(text);
        return make_node(std::move(v));
    }

    static ExprH regclass(std::string text)
    {
        ast::Expr v;
        v.kind = EK::cast;
        v.type = TypeName{"regclass"};
        v.args.push_back(literal(std::move(text)));
        return make_node(std::move(v));
    }

    // nextval('name'), currval's, setval's: the name.
    std::optional<ExprRef> sequence_name(ExprRef e) const
    {
        std::string_view op = e.op();
        if (op.starts_with("pg_catalog.")) op.remove_prefix(11);
        if (op != "nextval" && op != "currval" && op != "setval") return std::nullopt;
        if (e.args().empty() || !e.args()[0] || e.args()[0].kind() != EK::literal || e.args()[0].lit() != Lit::string) return std::nullopt;
        return e.args()[0];
    }

    std::string schema(uint64_t oid) const { return temp_id(oid) ? std::string("pg_temp") : st_.catalog().schema_name(oid); }

    // A relation's name as regclass reads it, with its schema (pg_temp a temporary one's);
    // none: it has one, or there is no such relation.
    std::optional<std::string> relation(std::string_view text) const
    {
        const auto parts = name_parts(text);
        if (parts.size() != 1 || parts[0].empty()) return std::nullopt;
        const auto key = st_.catalog().resolve("", parts[0]);
        if (key.empty()) return std::nullopt;
        const uint64_t s = key_schema(key);
        const auto sn = schema(s);
        if (sn.empty()) return std::nullopt;
        return sql_ident(sn) + "." + sql_ident(parts[0]);
    }

    std::optional<std::string> type(std::string_view name) const
    {
        std::string_view base = name;
        while (base.ends_with("[]")) base.remove_suffix(2);
        if (base.empty() || base.find('.') != std::string_view::npos) return std::nullopt;
        TypeName bare;
        bare.name = std::string(base);
        if (type_named(bare, nullptr)) return std::nullopt;   // a built-in's
        auto u = st_.catalog().user_type_def("", base);
        if (!u || temp_id(u->oid)) return std::nullopt;
        const auto sn = schema(u->name == base ? u->schema : u->mr_schema);
        if (sn.empty()) return std::nullopt;
        return sn + "." + std::string(name);
    }

    // The function a call names: its name with its schema and its RID (0: the binder says none,
    // the expression not one it takes). None: a built-in, one known.
    struct Called {
        std::string name;
        uint64_t rid{};
    };
    std::optional<Called> function(ExprRef e)
    {
        if (e.fn_rid()) return std::nullopt;
        const std::string_view op = e.op();
        const auto dot = op.rfind('.');
        const bool bare = dot == std::string_view::npos;
        const std::string_view name = bare ? op : op.substr(dot + 1);
        if (name.empty()) return std::nullopt;
        std::vector<uint64_t> schemas;
        if (bare) schemas = st_.catalog().function_schema_oids();
        else if (auto s = st_.catalog().schema_oid(op.substr(0, dot))) schemas.push_back(*s);
        // Those that have a function of the name.
        std::erase_if(schemas, [&](uint64_t s) { return st_.catalog().functions(s, name).empty(); });
        if (schemas.empty()) return std::nullopt;
        if (auto f = chosen(e)) {
            const auto fn = f->rid ? st_.catalog().function(f->rid) : nullptr;
            if (!fn) return std::nullopt;
            const auto sn = schema(fn->schema);
            if (sn.empty()) return std::nullopt;
            return Called{sn + "." + fn->name, fn->oid};
        }
        if (!bare || schemas.size() > 1 || pg_builtin_function_named(name)) return std::nullopt;
        const auto sn = schema(schemas[0]);
        if (sn.empty() || temp_id(schemas[0])) return std::nullopt;
        return Called{sn + "." + std::string(name)};
    }

    // The binder's record of the whole expression.
    void bind()
    {
        if (std::exchange(bound_, true)) return;
        TextPool pool;
        std::vector<SqlType> pts;
        Binder b(st_, pool, pts);
        b.resolutions = &rec_;
        if (bind_) bind_(b, *root_);
    }

    std::optional<Resolution> chosen(ExprRef e)
    {
        bind();
        auto it = rec_.nodes.find(e.id());
        if (it == rec_.nodes.end() || it->second.kind != Resolution::K::function) return std::nullopt;
        return it->second;
    }

    StoreAccess& st_;
    const ExprH& root_;
    const BindStored& bind_;
    bool bound_{};
    Resolutions rec_;
};

StoredText text_with_schemas(StoreAccess& st, std::string_view text, const BindStored& bind)
{
    StoredText r{{}, std::string(text)};
    auto stmts = parse_sql("SELECT " + r.text);
    if (!stmts || stmts->size() != 1) return r;
    const QueryH q = statement_query(*(*stmts)[0]);
    if (!q || q->items().size() != 1 || !q->items()[0].expr()) return r;
    const ExprH e = ExprH::l2(q.doc(), q->items()[0].expr());
    r.expr = with_schemas(st, e, bind);
    if (r.expr->id() == e->id()) return r;
    if (auto t = l3::stored_text(*r.expr)) r.text = std::move(*t);
    return r;
}

}   // namespace

ExprH with_schemas(StoreAccess& st, const ExprH& e, const BindStored& bind)
{
    if (!e) return e;
    ExprH r = Schemas(st, e, bind).expr(e);
    if (r->id() == e->id()) return e;
    if (const auto src = e->src()) return r.with_src(*src);
    return r;
}

ExprH with_schemas(StoreAccess& st, const ExprH& e, const Table& t)
{
    return with_schemas(st, e, BindStored([&](Binder& b, ExprRef x) { (void)b.bind_over_table(x, t, t.name); }));
}

void with_schemas(StoreAccess& st, Table& t)
{
    const BindStored value = [](Binder& b, ExprRef x) { (void)b.bind_scalar(x); };
    for (auto& c: t.cols) {
        if (c.default_ && !c.domain_default) c.default_ = with_schemas(st, c.default_, value);
        if (c.generated) c.generated = with_schemas(st, c.generated, t);
    }
    for (auto& k: t.checks) k.expr = with_schemas(st, k.expr, t);
    if (t.part_spec && std::ranges::any_of(t.part_spec->keys, [](const PartKeyDef& k) { return bool(k.expr); })) {
        auto spec = std::make_shared<PartSpecDef>(*t.part_spec);
        for (auto& k: spec->keys) k.expr = with_schemas(st, k.expr, t);
        t.part_spec = std::move(spec);
    }
}

void with_schemas(StoreAccess& st, const Table& t, Index& ix)
{
    for (auto& e: ix.exprs) e = with_schemas(st, e, t);
    ix.where = with_schemas(st, ix.where, t);
}

void with_schemas(StoreAccess& st, UserType& u)
{
    if (u.kind != 'd') return;
    Table pt;
    pt.name = u.name;
    Column v;
    v.name = "value";
    v.type = u.base;
    pt.cols.push_back(v);
    const BindStored over = [&](Binder& b, ExprRef x) { (void)b.bind_check_over(x, pt); };
    for (auto& k: u.checks) k.expr = with_schemas(st, k.expr, over);
    u.default_ = with_schemas(st, u.default_, [](Binder& b, ExprRef x) { (void)b.bind_scalar(x); });
}

StoredText when_with_schemas(StoreAccess& st, const Table& t, std::string_view when)
{
    return text_with_schemas(st, when, [&](Binder& b, ExprRef x) { (void)b.bind_over_tables(x, t, "new", "old"); });
}

StoredText default_with_schemas(StoreAccess& st, std::string_view text)
{
    return text_with_schemas(st, text, [](Binder& b, ExprRef x) { (void)b.bind_scalar(x); });
}

std::string default_shown(const std::string& text)
{
    if (!public_on_search_path() || text.find("public.") == std::string::npos) return text;
    auto stmts = parse_sql("SELECT " + text);
    if (!stmts || stmts->size() != 1) return text;
    const auto q = statement_query(*(*stmts)[0]);
    if (!q || q->items().size() != 1 || !q->items()[0].expr()) return text;
    return expr_sql_text(q->items()[0].expr());
}

}   // namespace memoria::sql
