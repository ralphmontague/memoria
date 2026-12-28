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

// M4 B2c3a (docs/sql-binder-writ-design.md): the one writer of L2 expressions, the parse's
// (sql_lower) and the binder's (ExprBuilder). A node made as an ast::Expr by value is
// finished as an L2 item of the writer's document when L2 holds its form and its operands
// are L2 items, else as an AST node over them. An operand may be an item of another
// document: reads follow pointers, and the writer's document keeps the operand's (B2c3d:
// its handle's `doc()`); a borrowed operand (no `doc()`: the binder's statement, which
// outlives the binder) only for a writer made to borrow (ExprBuilder's).
// B3d3: L2's queries too (`query`: a statement's, a subquery's, a range's), and the
// expressions that hold one or a window, an ORDER BY, SQL/JSON clauses. A deep writer
// (`deep()`: l3::l2_of's, the laws') writes an AST operand as an item too.
#pragma once

#include "ast.hpp"   // B6e3b: the AST, the writer's input (memoria/sql/ast.hpp with it)

#include "l3_ir.hpp"

#include <algorithm>
#include <memory>
#include <optional>
#include <string_view>
#include <vector>

namespace memoria::sql {

namespace l2w = memoria::sql::ir::l3;

// A writer's document: its items, and the documents of its items' operands it keeps.
struct L2Doc {
    logos::writ::WritCtr ctr;
    std::vector<std::shared_ptr<const void>> keeps;

    void keep(const std::shared_ptr<const void>& d)
    {
        if (std::ranges::find(keeps, d) == keeps.end()) keeps.push_back(d);
    }
};

class L2Writer {
    using TinyMapView = logos::writ::TinyMapView;
public:
    using DocP = std::shared_ptr<L2Doc>;

    L2Writer() = default;
    // One that takes borrowed operands (ExprBuilder's: the statement outlives it).
    explicit L2Writer(bool borrows) noexcept: borrows_(borrows) {}
    // One that writes an AST operand as an item of its document, and copies an L2 one of
    // another document (l3::l2_of's: its document the tree's alone).
    static L2Writer deep(DocP d)
    {
        L2Writer w;
        w.doc_ = std::move(d);
        w.deep_ = true;
        return w;
    }

    // The document's (made at the first item; none when L2 is off for the writer).
    const DocP& document() const noexcept { return doc_; }
    // A statement's own document: the one before given back (L2Scope's).
    DocP exchange(DocP d) noexcept { return std::exchange(doc_, std::move(d)); }
    // A fresh document, or none (a write's error: the nodes stay ASTs).
    static DocP fresh(size_t bytes = 1024)
    {
        auto d = logos::writ::WritCtr::make(bytes);
        return d ? std::make_shared<L2Doc>(L2Doc{std::move(*d), {}}) : nullptr;
    }

    // e finished: an L2 item of the document (made if none yet), its operands items. B2c4c2:
    // L2 holds every expression; a write's failure is out of memory (docs/error-model.md).
    ExprH finish(ast::Expr&& e)
    {
        if (!doc_) doc_ = fresh();
        if (!doc_) std::terminate();
        auto m = write(e);
        if (!m) [[unlikely]] {
            assert(false && "L2 holds every expression: a write fails only out of memory");
            std::terminate();
        }
        return ExprH::l2(doc_, ExprRef::of_l2(m->borrow()));
    }

    // B2c4d: a JSON_TABLE column's call (a writer's input, its holes null operands) as an
    // item of the document (made if none yet).
    ExprH finish_column_call(const ast::Expr& e)
    {
        if (!doc_) doc_ = fresh();
        if (!doc_) std::terminate();
        auto m = json(e, true);
        if (!m || !placed(*m, e)) std::terminate();   // out of memory
        return ExprH::l2(doc_, ExprRef::of_l2(m->borrow()));
    }

    template <typename T>
    static bool put(logos::writ::TinyMapView m, uint8_t k, const T& v) noexcept
    {
        return bool(logos::idl::set_field<T>(m, k, v));
    }
    static std::optional<uint8_t> flag(bool b) noexcept { return b ? std::optional<uint8_t>(1) : std::nullopt; }
    static std::optional<std::string_view> text(std::string_view s) noexcept
    {
        return s.empty() ? std::nullopt : std::optional<std::string_view>(s);
    }

#define L2_TRY(x) \
    if (!(x)) return std::nullopt
#define L2_LET(v, x)                     \
    auto v##_r = (x);                    \
    if (!v##_r) return std::nullopt;     \
    auto v = std::move(*v##_r)

    // e as an L2 item (l3.cpp's Writer's L2 form, the laws hold the two alike), its
    // operands L2 items already; none when L2 does not hold it.
    std::optional<logos::writ::TinyMapView> write(const ast::Expr& e)
    {
        auto m = item(e);
        if (!m) return std::nullopt;
        L2_TRY(placed(*m, e));
        return m;
    }
    // An item's place and parentheses (keys 40, 41).
    static bool placed(logos::writ::TinyMapView m, const ast::Expr& e)
    {
        if (e.pos && !put(m, 40, std::optional<uint32_t>(uint32_t(e.pos)))) return false;
        if (e.parens && e.kind != EK::subscript && !put(m, 41, std::optional<uint8_t>(1))) return false;
        if (e.src && !put(m, 46, std::optional<std::string_view>(*e.src))) return false;   // B2c4b
        return true;
    }

    // An operand an item may take as it is: an item of this document, of another it keeps
    // (not a deep writer's), or borrowed (a borrowing writer's).
    bool fits(const ExprH& a)
    {
        if (!a) return true;
        if (borrows_ || a->l2_map().holder() == doc_->ctr.holder()) return true;   // a borrowing writer's: the statement keeps them
        if (deep_ || !a.doc()) return false;
        doc_->keep(a.doc());
        return true;
    }

    // An operand's item: one it may take, else (B2c4c2) a copy of it in the document (a deep
    // writer's every item; another's of a document none keeps).
    std::optional<logos::writ::AnyVal> operand(const ExprH& h)
    {
        if (!h) return std::nullopt;
        if (fits(h)) return h->l2_map().to_anyval();
        auto m = write(node_value(*h, nullptr));
        if (!m) return std::nullopt;
        return m->to_anyval();
    }

    // Operand i, present (L2 holds no expression without its operand).
    bool arg(logos::writ::TinyMapView& m, uint8_t k, const ast::Expr& e, size_t i)
    {
        if (i >= e.args.size() || !e.args[i]) return false;
        auto v = operand(e.args[i]);
        return v && bool(m.put(k, *v));
    }
    bool opt(logos::writ::TinyMapView& m, uint8_t k, const ExprH& x)
    {
        if (!x) return true;
        auto v = operand(x);
        return v && bool(m.put(k, *v));
    }
    bool list(logos::writ::TinyMapView& m, uint8_t k, const std::vector<ExprH>& xs, size_t from)
    {
        auto a = doc_->ctr.make_array(std::max<size_t>(1, xs.size() - std::min(from, xs.size())));
        if (!a) return false;
        for (size_t i = from; i < xs.size(); i++) {
            auto v = operand(xs[i]);
            if (!v || !a->push_back(*v)) return false;
        }
        return bool(m.put(k, a->to_anyval()));
    }

    std::optional<logos::writ::TinyMapView> item(const ast::Expr& e)
    {
        logos::writ::WritCtr& d = doc_->ctr;
        switch (e.kind) {
            case EK::literal: {
                L2_LET(n, l2w::Lit::make(d));
                L2_TRY(n.set_kind(uint8_t(e.lit)));
                if (!e.text.empty()) { L2_TRY(n.set_text(std::string_view(e.text))); }
                return n.idl_map_;
            }
            case EK::column: {
                L2_LET(n, l2w::ColName::make(d));
                if (!e.qual.empty()) { L2_TRY(n.set_qual(std::string_view(e.qual))); }
                L2_TRY(n.set_name(e.text));
                if (e.star) { L2_TRY(n.set_star(uint8_t(1))); }
                return n.idl_map_;
            }
            case EK::param: {
                L2_LET(n, l2w::ParamRef::make(d));
                L2_TRY(n.set_n(int32_t(e.param)));
                return n.idl_map_;
            }
            case EK::default_: {
                L2_LET(n, l2w::DefaultExpr::make(d));
                return n.idl_map_;
            }
            case EK::unary: {
                L2_LET(n, l2w::Unary::make(d));
                L2_TRY(n.set_op(e.op));
                L2_TRY(arg(n.idl_map_, 2, e, 0));
                return n.idl_map_;
            }
            case EK::binary: {
                L2_LET(n, l2w::Binary::make(d));
                L2_TRY(n.set_op(e.op));
                L2_TRY(arg(n.idl_map_, 2, e, 0));
                L2_TRY(arg(n.idl_map_, 3, e, 1));
                return n.idl_map_;
            }
            case EK::func: {
                L2_LET(n, l2w::Func::make(d));
                // B2c4c2: an UPDATE target's call ("\x01field_set", ...): its text.
                if (!e.text.empty()) { L2_TRY(n.set_text(std::string_view(e.text))); }
                L2_TRY(n.set_name(e.op));
                L2_TRY(list(n.idl_map_, 2, e.args, 0));
                if (e.distinct) { L2_TRY(n.set_distinct(uint8_t(1))); }
                if (e.star) { L2_TRY(n.set_star(uint8_t(1))); }
                if (!e.arg_names.empty()) {
                    L2_LET(ns, logos::idl::Seq<l2w::Name>::make(d, e.arg_names.size()));
                    for (const auto& x: e.arg_names) {
                        L2_LET(nm, l2w::Name::make(d));
                        L2_TRY(nm.set_text(x));
                        L2_TRY(ns.push_back(nm));
                    }
                    L2_TRY(n.set_arg_names(ns));
                }
                if (e.variadic >= 0) { L2_TRY(n.set_variadic(int32_t(e.variadic))); }
                if (e.fn_rid) { L2_TRY(n.set_fn_rid(e.fn_rid)); }   // S9
                if (e.sql_syntax) { L2_TRY(n.set_sql_syntax(uint8_t(1))); }
                if (std::ranges::any_of(e.arg_name_pos, [](Pos p) { return p != 0; })) {
                    L2_LET(ps, logos::idl::Seq<int64_t>::make(d, e.arg_name_pos.size()));
                    for (Pos p: e.arg_name_pos) { L2_TRY(ps.push_back(int64_t(p))); }
                    L2_TRY(n.set_arg_name_pos(ps));
                }
                if (!e.qual.empty()) { L2_TRY(n.set_qual(std::string_view(e.qual))); }
                L2_TRY(opt(n.idl_map_, 9, e.filter));
                if (e.over) {
                    L2_LET(w, window(*e.over, {}));
                    L2_TRY(n.set_over(w));
                }
                if (!e.agg_order.empty()) {
                    L2_LET(ks, sort_keys(e.agg_order));
                    L2_TRY(n.set_agg_order(ks));
                }
                if (e.within_group) { L2_TRY(n.set_within_group(uint8_t(1))); }
                return n.idl_map_;
            }
            case EK::case_: {
                L2_LET(n, l2w::Case::make(d));
                if (!e.args.empty()) { L2_TRY(opt(n.idl_map_, 1, e.args[0])); }
                L2_TRY(list(n.idl_map_, 2, e.args, 1));
                L2_TRY(opt(n.idl_map_, 3, e.else_));
                return n.idl_map_;
            }
            case EK::cast: {
                L2_LET(n, l2w::Cast::make(d));
                L2_TRY(arg(n.idl_map_, 1, e, 0));
                L2_LET(t, type(e.type));
                L2_TRY(n.set_ty(t));
                if (e.op_pos) { L2_TRY(n.set_op_pos(uint32_t(e.op_pos))); }
                return n.idl_map_;
            }
            case EK::is: {
                L2_LET(n, l2w::Is::make(d));
                L2_TRY(arg(n.idl_map_, 1, e, 0));
                L2_TRY(n.set_what(e.op));
                if (e.args.size() > 1) { L2_TRY(opt(n.idl_map_, 3, e.args[1])); }
                if (e.negated) { L2_TRY(n.set_negated(uint8_t(1))); }
                return n.idl_map_;
            }
            case EK::between: {
                L2_LET(n, l2w::Between::make(d));
                L2_TRY(arg(n.idl_map_, 1, e, 0));
                L2_TRY(arg(n.idl_map_, 2, e, 1));
                L2_TRY(arg(n.idl_map_, 3, e, 2));
                if (e.negated) { L2_TRY(n.set_negated(uint8_t(1))); }
                if (e.symmetric) { L2_TRY(n.set_symmetric(uint8_t(1))); }
                return n.idl_map_;
            }
            case EK::in_list: {
                L2_LET(n, l2w::InList::make(d));
                L2_TRY(arg(n.idl_map_, 1, e, 0));
                L2_TRY(list(n.idl_map_, 2, e.args, 1));
                if (e.negated) { L2_TRY(n.set_negated(uint8_t(1))); }
                return n.idl_map_;
            }
            case EK::like: {
                L2_LET(n, l2w::Like::make(d));
                L2_TRY(n.set_op(e.op));
                L2_TRY(arg(n.idl_map_, 2, e, 0));
                L2_TRY(arg(n.idl_map_, 3, e, 1));
                if (e.args.size() > 2) { L2_TRY(opt(n.idl_map_, 4, e.args[2])); }
                if (e.negated) { L2_TRY(n.set_negated(uint8_t(1))); }
                return n.idl_map_;
            }
            case EK::row: {
                L2_LET(n, l2w::Row::make(d));
                L2_TRY(list(n.idl_map_, 1, e.args, 0));
                if (e.parens && e.args.size() > 1) { L2_TRY(n.set_bare(uint8_t(1))); }
                return n.idl_map_;
            }
            case EK::array: {
                if (e.query) return sublink(e, 4);
                L2_LET(n, l2w::Array::make(d));
                L2_TRY(list(n.idl_map_, 1, e.args, 0));
                return n.idl_map_;
            }
            case EK::subscript: {
                L2_LET(n, l2w::Subscript::make(d));
                if (e.spec) {   // B2c4c2: an assignment's, no base
                    if (!e.args.empty()) { L2_TRY(opt(n.idl_map_, 2, e.args[0])); }
                    if (e.args.size() > 1) { L2_TRY(opt(n.idl_map_, 3, e.args[1])); }
                    L2_TRY(n.set_spec(uint8_t(1)));
                }
                else {
                    L2_TRY(arg(n.idl_map_, 1, e, 0));
                    if (e.args.size() > 1) { L2_TRY(opt(n.idl_map_, 2, e.args[1])); }
                    if (e.args.size() > 2) { L2_TRY(opt(n.idl_map_, 3, e.args[2])); }
                }
                if (e.star) { L2_TRY(n.set_slice(uint8_t(1))); }
                if (e.parens) { L2_TRY(n.set_parens(uint8_t(1))); }
                return n.idl_map_;
            }
            case EK::any_array: {
                L2_LET(n, l2w::AnyArray::make(d));
                L2_TRY(n.set_op(e.op));
                L2_TRY(arg(n.idl_map_, 2, e, 0));
                L2_TRY(arg(n.idl_map_, 3, e, 1));
                if (e.text == "all") { L2_TRY(n.set_all(uint8_t(1))); }
                return n.idl_map_;
            }
            case EK::field: {
                L2_LET(n, l2w::Field::make(d));
                L2_TRY(arg(n.idl_map_, 1, e, 0));
                L2_TRY(n.set_name(e.text));
                if (e.star) { L2_TRY(n.set_star(uint32_t(1))); }
                if (e.of) { L2_TRY(n.set_of(e.of)); }   // S10
                return n.idl_map_;
            }
            case EK::collate: {
                L2_LET(n, l2w::Collate::make(d));
                L2_TRY(arg(n.idl_map_, 1, e, 0));
                L2_TRY(n.set_name(e.text));
                return n.idl_map_;
            }
            case EK::exists: return sublink(e, 1);
            case EK::subquery: return sublink(e, 2);
            case EK::in_query: return sublink(e, 3);
            case EK::json_ctor:
            case EK::is_json: return json(e);
        }
        return std::nullopt;
    }

    // ---- B3d3: the forms with a query, a window, a sort, SQL/JSON clauses; the queries.

    std::optional<l2w::TypeRef> type(const TypeName& ty)
    {
        L2_LET(t, l2w::TypeRef::make(doc_->ctr));
        L2_TRY(t.set_name(ty.name));
        if (ty.m1 >= 0) { L2_TRY(t.set_m1(ty.m1)); }
        if (ty.m2 != NoMod) { L2_TRY(t.set_m2(ty.m2)); }
        if (!ty.collation.empty()) { L2_TRY(t.set_collation(std::string_view(ty.collation))); }
        if (ty.pos) { L2_TRY(t.set_pos(uint32_t(ty.pos))); }
        if (ty.coll_pos) { L2_TRY(t.set_coll_pos(uint32_t(ty.coll_pos))); }
        return t;
    }

    std::optional<logos::idl::Seq<l2w::Name>> names(const std::vector<std::string>& xs)
    {
        L2_LET(r, logos::idl::Seq<l2w::Name>::make(doc_->ctr, std::max<size_t>(1, xs.size())));
        for (const auto& x: xs) {
            L2_LET(n, l2w::Name::make(doc_->ctr));
            L2_TRY(n.set_text(x));
            L2_TRY(r.push_back(n));
        }
        return r;
    }

    // A subquery: kind 1 EXISTS, 2 a scalar one, 3 lhs op ANY | ALL | IN, 4 ARRAY(query).
    std::optional<logos::writ::TinyMapView> sublink(const ast::Expr& e, uint8_t kind)
    {
        if (!e.query) return std::nullopt;
        L2_LET(n, l2w::SubLink::make(doc_->ctr));
        L2_TRY(n.set_kind(kind));
        if (kind == 3) {
            L2_TRY(arg(n.idl_map_, 2, e, 0));
            if (!e.op.empty()) { L2_TRY(n.set_op(std::string_view(e.op))); }
            if (!e.text.empty()) { L2_TRY(n.set_quant(std::string_view(e.text))); }
        }
        if (e.negated) { L2_TRY(n.set_negated(uint8_t(1))); }
        L2_LET(q, query(*e.query));
        L2_TRY(n.set_query(q));
        return n.idl_map_;
    }

    std::optional<logos::idl::Seq<l2w::SortKey>> sort_keys(const std::vector<OrderItem>& xs)
    {
        L2_LET(r, logos::idl::Seq<l2w::SortKey>::make(doc_->ctr, std::max<size_t>(1, xs.size())));
        for (const auto& o: xs) {
            L2_LET(k, l2w::SortKey::make(doc_->ctr));
            if (!o.expr) return std::nullopt;
            L2_TRY(opt(k.idl_map_, 1, o.expr));
            if (o.desc) { L2_TRY(k.set_desc(uint8_t(1))); }
            if (o.nulls) { L2_TRY(k.set_nulls(uint8_t(o.nulls))); }
            L2_TRY(r.push_back(k));
        }
        return r;
    }

    // A window: an OVER's (no name) or a WINDOW clause's entry.
    std::optional<l2w::WindowDef> window(const WindowDef& w, std::string_view name)
    {
        logos::writ::WritCtr& d = doc_->ctr;
        L2_LET(n, l2w::WindowDef::make(d));
        if (!name.empty()) { L2_TRY(n.set_name(std::string_view(name))); }
        if (!w.ref.empty()) { L2_TRY(n.set_base(std::string_view(w.ref))); }
        if (!w.partition.empty()) { L2_TRY(list(n.idl_map_, 3, w.partition, 0)); }
        if (!w.order.empty()) {
            L2_LET(ks, sort_keys(w.order));
            L2_TRY(n.set_order_by(ks));
        }
        if (w.mode != FrameMode::none) {
            L2_TRY(n.set_mode(uint8_t(w.mode)));
            auto bound = [&](const FrameBound& b) -> std::optional<l2w::FrameBound> {
                L2_LET(x, l2w::FrameBound::make(d));
                L2_TRY(x.set_kind(uint8_t(b.kind)));
                if (b.pos) { L2_TRY(x.set_pos(uint32_t(b.pos))); }
                L2_TRY(opt(x.idl_map_, 2, b.n));
                return x;
            };
            L2_LET(st, bound(w.start));
            L2_LET(en, bound(w.end));
            L2_TRY(n.set_start(st));
            L2_TRY(n.set_end(en));
        }
        if (w.exclude) { L2_TRY(n.set_exclude(uint8_t(w.exclude))); }
        if (w.between) { L2_TRY(n.set_between(uint8_t(1))); }
        if (w.bare) { L2_TRY(n.set_bare(uint8_t(1))); }
        if (w.pos) { L2_TRY(n.set_pos(uint32_t(w.pos))); }
        return n;
    }

    std::optional<std::optional<l2w::JsonFormat>> json_format(const JsonFormat& f)
    {
        if (!f.json && f.encoding.empty() && !f.pos && !f.enc_pos) return std::optional<l2w::JsonFormat>{};
        L2_LET(n, l2w::JsonFormat::make(doc_->ctr));
        if (f.json) { L2_TRY(n.set_json(uint8_t(1))); }
        if (!f.encoding.empty()) { L2_TRY(n.set_encoding(std::string_view(f.encoding))); }
        if (f.pos) { L2_TRY(n.set_pos(uint32_t(f.pos))); }
        if (f.enc_pos) { L2_TRY(n.set_enc_pos(uint32_t(f.enc_pos))); }
        return std::optional<l2w::JsonFormat>(n);
    }

    std::optional<std::optional<l2w::JsonBehavior>> json_behavior(const JsonClause::Behavior& b)
    {
        if (b.kind.empty()) return std::optional<l2w::JsonBehavior>{};
        L2_LET(n, l2w::JsonBehavior::make(doc_->ctr));
        L2_TRY(n.set_kind(b.kind));
        if (b.def >= 0) { L2_TRY(n.set_def(int32_t(b.def))); }
        if (b.pos) { L2_TRY(n.set_pos(uint32_t(b.pos))); }
        return std::optional<l2w::JsonBehavior>(n);
    }

    // A SQL/JSON constructor or IS JSON, its clauses as parsed (ExprRef::json() reads them);
    // `holes`: a JSON_TABLE column's function, its absent operands' places written (B3d4).
    std::optional<logos::writ::TinyMapView> json(const ast::Expr& e, bool holes = false)
    {
        if (!e.json) return std::nullopt;
        const JsonClause& j = *e.json;
        logos::writ::WritCtr& d = doc_->ctr;
        L2_LET(n, l2w::Json::make(d));
        if (e.query) {
            L2_LET(q, query(*e.query));
            L2_TRY(n.set_query(q));
        }
        if (!e.agg_order.empty()) {
            L2_LET(ks, sort_keys(e.agg_order));
            L2_TRY(n.set_agg_order(ks));
        }
        L2_TRY(opt(n.idl_map_, 19, e.filter));
        if (e.over) {
            L2_LET(w, window(*e.over, {}));
            L2_TRY(n.set_over(w));
        }
        if (e.kind == EK::is_json) { L2_TRY(n.set_is_json(uint8_t(1))); }
        L2_TRY(n.set_form(j.form));
        if (holes) {
            std::vector<ExprH> given;
            L2_LET(hs, logos::idl::Seq<int64_t>::make(d, std::max<size_t>(1, e.args.size())));
            for (size_t i = 0; i < e.args.size(); i++) {
                if (e.args[i]) given.push_back(e.args[i]);
                else { L2_TRY(hs.push_back(int64_t(i))); }
            }
            L2_TRY(list(n.idl_map_, 3, given, 0));
            L2_TRY(n.set_holes(hs));
        }
        else {
            L2_TRY(list(n.idl_map_, 3, e.args, 0));
        }
        if (e.negated) { L2_TRY(n.set_negated(uint8_t(1))); }
        // The formats as parsed: one an argument, or none (IS JSON's).
        bool any_format = j.formats.size() != e.args.size();
        for (const auto& f: j.formats) any_format = any_format || f.json || !f.encoding.empty() || f.pos || f.enc_pos;
        if (any_format) {
            L2_LET(fs, logos::idl::Seq<l2w::JsonFormat>::make(d, std::max<size_t>(1, j.formats.size())));
            for (const auto& f: j.formats) {
                L2_LET(x, l2w::JsonFormat::make(d));
                if (f.json) { L2_TRY(x.set_json(uint8_t(1))); }
                if (!f.encoding.empty()) { L2_TRY(x.set_encoding(std::string_view(f.encoding))); }
                if (f.pos) { L2_TRY(x.set_pos(uint32_t(f.pos))); }
                if (f.enc_pos) { L2_TRY(x.set_enc_pos(uint32_t(f.enc_pos))); }
                L2_TRY(fs.push_back(x));
            }
            L2_TRY(n.set_formats(fs));
        }
        L2_LET(f, json_format(j.format));
        L2_TRY(n.set_format(f));
        if (j.absent >= 0) { L2_TRY(n.set_absent(int32_t(j.absent))); }
        if (j.unique >= 0) { L2_TRY(n.set_unique(int32_t(j.unique))); }
        if (j.returning) {
            L2_LET(t, type(j.ret));
            L2_TRY(n.set_returning(t));
        }
        if (j.ret_pos) { L2_TRY(n.set_ret_pos(uint32_t(j.ret_pos))); }
        L2_LET(rf, json_format(j.ret_format));
        L2_TRY(n.set_ret_format(rf));
        if (!j.names.empty()) {
            L2_LET(ns, names(j.names));
            L2_TRY(n.set_names(ns));
        }
        if (j.wrapper >= 0) { L2_TRY(n.set_wrapper(int32_t(j.wrapper))); }
        if (j.quotes >= 0) { L2_TRY(n.set_quotes(int32_t(j.quotes))); }
        L2_LET(oe, json_behavior(j.on_empty));
        L2_TRY(n.set_on_empty(oe));
        L2_LET(oerr, json_behavior(j.on_error));
        L2_TRY(n.set_on_error(oerr));
        if (!j.column.empty()) { L2_TRY(n.set_column(std::string_view(j.column))); }
        return n.idl_map_;
    }

    // A query as written (B3b's form): its expressions the items they are (a deep
    // writer's: an AST one written); none when L2 does not hold it.
    // A data-modifying WITH query: B4d, its statement at the top (`top`: a statement's
    // query); B2c4c, a mark nested (an error, the binder's).
    std::optional<l2w::Query> query(const ast::Query& q, bool top = false)
    {
        logos::writ::WritCtr& d = doc_->ctr;
        L2_LET(n, l2w::Query::make(d));
        if (q.pos) { L2_TRY(n.set_pos(uint32_t(q.pos))); }
        if (!q.with.empty()) {
            L2_LET(cs, ctes(q.with, top));   // B4d: a statement's query's data-modifying WITH queries' statements
            L2_TRY(n.set_ctes(cs));
        }
        if (q.recursive) { L2_TRY(n.set_recursive(uint8_t(1))); }
        if (q.op != SetOp::none) {
            if (!q.left || !q.right) return std::nullopt;
            L2_TRY(n.set_setop(uint8_t(q.op)));
            if (q.all) { L2_TRY(n.set_all(uint8_t(1))); }
            L2_LET(l, query(*q.left));
            L2_LET(r, query(*q.right));
            L2_TRY(n.set_lhs(l));
            L2_TRY(n.set_rhs(r));
        }
        else if (q.is_values) {
            L2_LET(rows, logos::idl::Seq<l2w::Row>::make(d, std::max<size_t>(1, q.values.size())));
            for (const auto& row: q.values) {
                L2_LET(r, l2w::Row::make(d));
                L2_TRY(list(r.idl_map_, 1, row, 0));
                L2_TRY(rows.push_back(r));
            }
            L2_TRY(n.set_rows(rows));
        }
        else {
            L2_TRY(select(q, n));
        }
        if (!q.order.empty()) {
            L2_LET(ks, sort_keys(q.order));
            L2_TRY(n.set_order_by(ks));
        }
        L2_TRY(opt(n.idl_map_, 18, q.limit));
        L2_TRY(opt(n.idl_map_, 19, q.offset));
        if (q.with_ties) { L2_TRY(n.set_with_ties(uint8_t(1))); }
        if (!q.locks.empty()) {
            L2_LET(ls, logos::idl::Seq<l2w::RowLock>::make(d, q.locks.size()));
            for (const auto& l: q.locks) {
                L2_LET(x, l2w::RowLock::make(d));
                L2_TRY(x.set_strength(l.strength));
                if (l.wait) { L2_TRY(x.set_wait(l.wait)); }
                if (!l.of.empty()) {
                    L2_LET(of, logos::idl::Seq<l2w::ColName>::make(d, l.of.size()));
                    for (const auto& name: l.of) {
                        L2_LET(c, l2w::ColName::make(d));
                        if (!name.schema.empty()) { L2_TRY(c.set_qual(std::string_view(name.schema))); }
                        L2_TRY(c.set_name(std::string_view(name.name)));
                        if (name.pos) { L2_TRY(c.set_pos(uint32_t(name.pos))); }
                        L2_TRY(of.push_back(c));
                    }
                    L2_TRY(x.set_of(of));
                }
                L2_TRY(ls.push_back(x));
            }
            L2_TRY(n.set_locks(ls));
        }
        if (q.is_return) { L2_TRY(n.set_is_return(uint8_t(1))); }
        if (q.modify) {
            L2_LET(m, modify(*q.modify));
            L2_TRY(n.set_modify(m));
        }
        return n;
    }

    // S9c: what a query that writes does.
    std::optional<logos::idl::Seq<l2w::Assign>> assigns(const std::vector<ast::Assign>& xs)
    {
        logos::writ::WritCtr& d = doc_->ctr;
        L2_LET(r, logos::idl::Seq<l2w::Assign>::make(d, std::max<size_t>(1, xs.size())));
        for (const auto& a: xs) {
            L2_LET(x, l2w::Assign::make(d));
            L2_TRY(x.set_attnum(a.attnum));
            if (!a.name.empty()) { L2_TRY(x.set_name(std::string_view(a.name))); }
            L2_TRY(opt(x.idl_map_, 3, a.value));
            if (!a.fields.empty()) {
                L2_LET(ns, names(a.fields));
                L2_TRY(x.set_fields(ns));
            }
            if (!a.subs.empty()) { L2_TRY(list(x.idl_map_, 5, a.subs, 0)); }
            L2_TRY(r.push_back(x));
        }
        return r;
    }

    std::optional<l2w::Modify> modify(const ast::Modify& m)
    {
        logos::writ::WritCtr& d = doc_->ctr;
        L2_LET(n, l2w::Modify::make(d));
        L2_TRY(n.set_command(uint8_t(m.command)));
        if (!m.sets.empty()) {
            L2_LET(ss, assigns(m.sets));
            L2_TRY(n.set_sets(ss));
        }
        if (m.overriding) { L2_TRY(n.set_overriding(uint8_t(m.overriding))); }
        if (m.source) {
            L2_LET(s, query(*m.source));
            L2_TRY(n.set_source(s));
        }
        if (m.conflict) { L2_TRY(n.set_conflict(uint8_t(m.conflict))); }
        if (!m.keys.empty()) { L2_TRY(list(n.idl_map_, 6, m.keys, 0)); }
        L2_TRY(opt(n.idl_map_, 7, m.keys_cond));
        if (!m.constraint.empty()) { L2_TRY(n.set_constraint(std::string_view(m.constraint))); }
        if (!m.conflict_sets.empty()) {
            L2_LET(ss, assigns(m.conflict_sets));
            L2_TRY(n.set_conflict_sets(ss));
        }
        L2_TRY(opt(n.idl_map_, 11, m.conflict_cond));
        if (!m.whens.empty()) {
            L2_LET(ws, logos::idl::Seq<l2w::ModifyWhen>::make(d, m.whens.size()));
            for (const auto& w: m.whens) {
                L2_LET(x, l2w::ModifyWhen::make(d));
                L2_TRY(x.set_matched(uint8_t(w.match)));
                L2_TRY(opt(x.idl_map_, 2, w.cond));
                L2_TRY(x.set_action(uint8_t(w.action)));
                if (!w.sets.empty()) {
                    L2_LET(ss, assigns(w.sets));
                    L2_TRY(x.set_sets(ss));
                }
                if (w.overriding) { L2_TRY(x.set_overriding(uint8_t(w.overriding))); }
                L2_TRY(ws.push_back(x));
            }
            L2_TRY(n.set_whens(ws));
        }
        return n;
    }

    // A WITH list. A data-modifying query (B4b): its statement and the mark when `stmts`
    // (a DML statement's WITH), the mark alone otherwise (a query's: the binder's error).
    std::optional<logos::idl::Seq<l2w::Cte>> ctes(const std::vector<ast::Cte>& with, bool stmts)
    {
        logos::writ::WritCtr& d = doc_->ctr;
        L2_LET(cs, logos::idl::Seq<l2w::Cte>::make(d, std::max<size_t>(1, with.size())));
        for (const auto& c: with) {
            const bool modifies = c.dml || c.modifies;
            if (!modifies && !c.query) return std::nullopt;
            L2_LET(x, l2w::Cte::make(d));
            L2_TRY(x.set_name(c.name));
            if (!c.cols.empty()) {
                L2_LET(ns, names(c.cols));
                L2_TRY(x.set_cols(ns));
            }
            if (modifies) {
                L2_TRY(x.set_modifies(uint8_t(1)));
                if (stmts && c.dml) {
                    if (c.dml->item) {   // B4d: written already: taken when of this document, else copied
                        if (borrows_ || c.dml->item.m.holder() == d.holder()) {
                            L2_TRY(x.idl_map_.put(5, c.dml->item.m.to_anyval()));
                        }
                        else {
                            L2_LET(st, dml(*dml_value(DmlRef::of_l2(c.dml->item.m))));
                            L2_TRY(x.set_stmt(st));
                        }
                    }
                    else {
                        L2_LET(st, dml(*c.dml));
                        L2_TRY(x.set_stmt(st));
                    }
                }
            }
            else {
                L2_LET(cq, query(*c.query));
                L2_TRY(x.set_query(cq));
            }
            if (c.pos) { L2_TRY(x.set_pos(uint32_t(c.pos))); }
            L2_TRY(cs.push_back(x));
        }
        return cs;
    }

    std::optional<logos::idl::Seq<l2w::Item>> items(const std::vector<ast::SelectItem>& xs)
    {
        logos::writ::WritCtr& d = doc_->ctr;
        L2_LET(is, logos::idl::Seq<l2w::Item>::make(d, std::max<size_t>(1, xs.size())));
        for (const auto& it: xs) {
            L2_LET(x, l2w::Item::make(d));
            L2_TRY(opt(x.idl_map_, 1, it.expr));
            if (!it.alias.empty()) { L2_TRY(x.set_alias(std::string_view(it.alias))); }
            if (it.star) { L2_TRY(x.set_star(uint8_t(1))); }
            if (!it.star_qual.empty()) { L2_TRY(x.set_star_qual(std::string_view(it.star_qual))); }
            if (it.pos) { L2_TRY(x.set_pos(uint32_t(it.pos))); }
            L2_TRY(is.push_back(x));
        }
        return is;
    }

    std::optional<logos::idl::Seq<l2w::Range>> ranges(const std::vector<ast::TableRefP>& xs)
    {
        L2_LET(rs, logos::idl::Seq<l2w::Range>::make(doc_->ctr, std::max<size_t>(1, xs.size())));
        for (const auto& t: xs) {
            if (!t) return std::nullopt;
            L2_LET(r, range(*t));
            L2_TRY(rs.push_back(r));
        }
        return rs;
    }

    // ---- B4b: the DML statements.

    std::optional<logos::idl::Seq<int64_t>> positions(const std::vector<Pos>& ps)
    {
        L2_LET(r, logos::idl::Seq<int64_t>::make(doc_->ctr, std::max<size_t>(1, ps.size())));
        for (Pos p: ps) { L2_TRY(r.push_back(int64_t(p))); }
        return r;
    }

    std::optional<logos::idl::Seq<l2w::SetItem>> set_items(const std::vector<std::pair<std::string, ExprH>>& xs)
    {
        logos::writ::WritCtr& d = doc_->ctr;
        L2_LET(r, logos::idl::Seq<l2w::SetItem>::make(d, std::max<size_t>(1, xs.size())));
        for (const auto& [name, e]: xs) {
            L2_LET(x, l2w::SetItem::make(d));
            L2_TRY(x.set_name(name));
            L2_TRY(opt(x.idl_map_, 2, e));
            L2_TRY(r.push_back(x));
        }
        return r;
    }

    std::optional<l2w::OnConflict> conflict(const ast::OnConflict& c)
    {
        L2_LET(x, l2w::OnConflict::make(doc_->ctr));
        if (!c.cols.empty()) {
            L2_LET(ns, names(c.cols));
            L2_TRY(x.set_cols(ns));
        }
        if (!c.exprs.empty()) {
            // The keys' expressions, some none (a column's): the present ones, the places of
            // the others (`holes`: ExprRef::Args reads them as none in their places).
            std::vector<ExprH> given;
            L2_LET(hs, logos::idl::Seq<int64_t>::make(doc_->ctr, c.exprs.size()));
            for (size_t i = 0; i < c.exprs.size(); i++) {
                if (c.exprs[i]) given.push_back(c.exprs[i]);
                else { L2_TRY(hs.push_back(int64_t(i))); }
            }
            if (!given.empty()) { L2_TRY(list(x.idl_map_, 2, given, 0)); }
            if (given.size() != c.exprs.size()) { L2_TRY(x.set_holes(hs)); }
        }
        L2_TRY(opt(x.idl_map_, 3, c.index_where));
        if (!c.constraint.empty()) { L2_TRY(x.set_constraint(std::string_view(c.constraint))); }
        if (c.update) { L2_TRY(x.set_update(uint8_t(1))); }
        if (!c.sets.empty()) {
            L2_LET(ss, set_items(c.sets));
            L2_TRY(x.set_sets(ss));
        }
        L2_TRY(opt(x.idl_map_, 7, c.where));
        return x;
    }

    std::optional<l2w::MergeWhen> when(const ast::MergeWhen& w)
    {
        L2_LET(x, l2w::MergeWhen::make(doc_->ctr));
        L2_TRY(x.set_matched(uint8_t(w.match)));
        L2_TRY(opt(x.idl_map_, 2, w.cond));
        L2_TRY(x.set_action(uint8_t(w.action)));
        if (!w.sets.empty()) {
            L2_LET(ss, set_items(w.sets));
            L2_TRY(x.set_sets(ss));
        }
        if (!w.set_pos.empty()) {
            L2_LET(ps, positions(w.set_pos));
            L2_TRY(x.set_set_pos(ps));
        }
        if (!w.cols.empty()) {
            L2_LET(ns, names(w.cols));
            L2_TRY(x.set_cols(ns));
        }
        if (!w.col_pos.empty()) {
            L2_LET(ps, positions(w.col_pos));
            L2_TRY(x.set_col_pos(ps));
        }
        if (!w.values.empty()) { L2_TRY(list(x.idl_map_, 8, w.values, 0)); }
        if (w.default_values) { L2_TRY(x.set_default_values(uint8_t(1))); }
        if (w.overriding) { L2_TRY(x.set_overriding(uint8_t(w.overriding))); }
        if (w.pos) { L2_TRY(x.set_pos(uint32_t(w.pos))); }
        return x;
    }

    // M4 B5a: a session's small statement as written (is_utility's kinds): the AST's fields
    // of the Utility form, those it has.
    // A statement's query's item: an L2 query of this document taken as it is (a borrowing
    // writer's too); another copied, an AST one written (B4d's, B6c's).
    std::optional<logos::writ::AnyVal> stmt_query(const QueryH& h)
    {
        const QueryRef r = *h;
        if (r.is_l2() && (borrows_ || r.l2_map().holder() == doc_->ctr.holder())) return r.l2_map().to_anyval();
        const ast::QueryP q = query_ast(r, nullptr);
        if (!q) return std::nullopt;
        L2_LET(sq, query(*q));
        return sq.idl_map_.to_anyval();
    }

    std::optional<l2w::Utility> utility(const ast::Draft& s)
    {
        logos::writ::WritCtr& d = doc_->ctr;
        L2_LET(x, l2w::Utility::make(d));
        auto strs = [&](const std::vector<std::string>& xs, auto set) -> bool {
            if (xs.empty()) return true;
            auto ns = names(xs);
            return ns && bool((x.*set)(*ns));
        };
        if (!s.name.empty()) { L2_TRY(x.set_name(std::string_view(s.name))); }
        L2_TRY(strs(s.names, &l2w::Utility::set_names));
        L2_TRY(strs(s.schemas, &l2w::Utility::set_schemas));
        L2_TRY(strs(s.values, &l2w::Utility::set_values));
        if (!s.object_kind.empty()) { L2_TRY(x.set_object_kind(std::string_view(s.object_kind))); }
        if (!s.target.empty()) { L2_TRY(x.set_target(std::string_view(s.target))); }
        if (!s.alter_op.empty()) { L2_TRY(x.set_alter_op(std::string_view(s.alter_op))); }
        if (s.local) { L2_TRY(x.set_local(uint8_t(1))); }
        if (s.or_replace) { L2_TRY(x.set_or_replace(uint8_t(1))); }
        if (s.concurrently) { L2_TRY(x.set_concurrently(uint8_t(1))); }
        if (s.cascade) { L2_TRY(x.set_cascade(uint8_t(1))); }
        if (s.restart_identity) { L2_TRY(x.set_restart_identity(uint8_t(1))); }
        if (!s.only_names.empty()) {
            L2_LET(os, logos::idl::Seq<int64_t>::make(d, s.only_names.size()));
            for (uint8_t o: s.only_names) { L2_TRY(os.push_back(int64_t(o))); }
            L2_TRY(x.set_only_names(os));
        }
        if (s.reloptions_pos) { L2_TRY(x.set_reloptions_pos(uint32_t(s.reloptions_pos))); }
        if (!s.types.empty()) {
            L2_LET(ts, logos::idl::Seq<l2w::TypeRef>::make(d, s.types.size()));
            for (const auto& t: s.types) {
                L2_LET(r, type(t));
                L2_TRY(ts.push_back(r));
            }
            L2_TRY(x.set_types(ts));
        }
        if (!s.args.empty()) { L2_TRY(list(x.idl_map_, 16, s.args, 0)); }
        if (s.call) {
            L2_LET(c, operand(s.call));
            L2_TRY(x.idl_map_.put(17, c));
        }
        if (!s.exec_name.empty()) { L2_TRY(x.set_exec_name(std::string_view(s.exec_name))); }
        if (s.kind == SK::declare_cursor) {
            if (s.cursor.binary) { L2_TRY(x.set_cursor_binary(uint8_t(1))); }
            if (s.cursor.hold) { L2_TRY(x.set_cursor_hold(uint8_t(1))); }
            if (s.cursor.scroll) { L2_TRY(x.set_cursor_scroll(int32_t(s.cursor.scroll))); }
        }
        if (s.kind == SK::fetch) {
            L2_TRY(x.set_fetch_dir(std::string_view(s.fetch.dir)));
            L2_TRY(x.set_fetch_count(s.fetch.count));
            if (s.fetch.all) { L2_TRY(x.set_fetch_all(uint8_t(1))); }
            if (s.fetch.move) { L2_TRY(x.set_fetch_move(uint8_t(1))); }
        }
        if (s.query) {   // B6c: EXPLAIN's, DECLARE's
            L2_LET(q, stmt_query(s.query));
            L2_TRY(x.idl_map_.put(26, q));
        }
        if (s.pos) { L2_TRY(x.set_pos(uint32_t(s.pos))); }
        return x;
    }

    // A sequence's options as written (SeqOption's).
    std::optional<logos::idl::Seq<l2w::SeqOption>> seq_opts(const std::vector<SeqOpt>& xs)
    {
        logos::writ::WritCtr& d = doc_->ctr;
        L2_LET(os, logos::idl::Seq<l2w::SeqOption>::make(d, std::max<size_t>(1, xs.size())));
        for (const auto& o: xs) {
            L2_LET(y, l2w::SeqOption::make(d));
            L2_TRY(y.set_name(o.name));
            if (o.no) { L2_TRY(y.set_no(uint8_t(1))); }
            if (o.has_value) { L2_TRY(y.set_value(std::string_view(o.value))); }
            if (!o.type.name.empty()) {
                L2_LET(t, type(o.type));
                L2_TRY(y.set_ty(t));
            }
            if (!o.names.empty()) {
                L2_LET(ns, names(o.names));
                L2_TRY(y.set_names(ns));
            }
            if (o.pos) { L2_TRY(y.set_pos(uint32_t(o.pos))); }
            L2_TRY(os.push_back(y));
        }
        return os;
    }

    // A column's definition as written (ColumnSpec): B5d's, B5g's.
    std::optional<l2w::ColumnSpec> column(const ColumnDef& c)
    {
        logos::writ::WritCtr& d = doc_->ctr;
        L2_LET(x, l2w::ColumnSpec::make(d));
        if (!c.name.empty()) { L2_TRY(x.set_name(std::string_view(c.name))); }
        if (!c.type.name.empty()) {
            L2_LET(t, type(c.type));
            L2_TRY(x.set_ty(t));
        }
        if (c.options_only) { L2_TRY(x.set_options_only(uint8_t(1))); }
        if (c.not_null) { L2_TRY(x.set_not_null(uint8_t(1))); }
        if (!c.nn_name.empty()) { L2_TRY(x.set_nn_name(std::string_view(c.nn_name))); }
        if (c.primary) { L2_TRY(x.set_primary(uint8_t(1))); }
        if (c.unique) { L2_TRY(x.set_unique(uint8_t(1))); }
        if (c.default_) {
            L2_LET(v, operand(c.default_));
            L2_TRY(x.idl_map_.put(8, v));
        }
        if (c.identity) { L2_TRY(x.set_identity(uint8_t(c.identity))); }
        if (!c.identity_opts.empty()) {
            L2_LET(os, seq_opts(c.identity_opts));
            L2_TRY(x.set_identity_opts(os));
        }
        if (c.generated) {
            L2_LET(v, operand(c.generated));
            L2_TRY(x.idl_map_.put(11, v));
        }
        if (c.gen_kind) { L2_TRY(x.set_gen_kind(uint8_t(c.gen_kind))); }
        return x;
    }

    std::optional<l2w::CheckSpec> check(const CheckDef& c)
    {
        L2_LET(x, l2w::CheckSpec::make(doc_->ctr));
        if (!c.name.empty()) { L2_TRY(x.set_name(std::string_view(c.name))); }
        if (c.expr) {
            L2_LET(v, operand(c.expr));
            L2_TRY(x.idl_map_.put(2, v));
        }
        if (c.not_valid) { L2_TRY(x.set_not_valid(uint8_t(1))); }
        return x;
    }

    // M4 B5d: a type's or a domain's statement as written (is_type_def's kinds).
    std::optional<l2w::TypeDef> type_def(const ast::Draft& s)
    {
        logos::writ::WritCtr& d = doc_->ctr;
        L2_LET(x, l2w::TypeDef::make(d));
        auto strs = [&](const std::vector<std::string>& xs, auto set) -> bool {
            if (xs.empty()) return true;
            auto ns = names(xs);
            return ns && bool((x.*set)(*ns));
        };
        if (!s.name.empty()) { L2_TRY(x.set_name(std::string_view(s.name))); }
        if (!s.schema.empty()) { L2_TRY(x.set_schema_name(std::string_view(s.schema))); }
        if (s.name_pos) { L2_TRY(x.set_name_pos(uint32_t(s.name_pos))); }
        if (!s.object_kind.empty()) { L2_TRY(x.set_object_kind(std::string_view(s.object_kind))); }
        L2_TRY(strs(s.values, &l2w::TypeDef::set_values));
        if (!s.columns.empty()) {
            L2_LET(cs, logos::idl::Seq<l2w::ColumnSpec>::make(d, s.columns.size()));
            for (const auto& c: s.columns) {
                L2_LET(y, column(c));
                L2_TRY(cs.push_back(y));
            }
            L2_TRY(x.set_columns(cs));
        }
        if (!s.checks.empty()) {
            L2_LET(cs, logos::idl::Seq<l2w::CheckSpec>::make(d, s.checks.size()));
            for (const auto& c: s.checks) {
                L2_LET(y, check(c));
                L2_TRY(cs.push_back(y));
            }
            L2_TRY(x.set_checks(cs));
        }
        if (s.type_pos) { L2_TRY(x.set_type_pos(uint32_t(s.type_pos))); }
        if (!s.alter_op.empty()) { L2_TRY(x.set_alter_op(std::string_view(s.alter_op))); }
        if (s.cascade) { L2_TRY(x.set_cascade(uint8_t(1))); }
        if (s.if_exists) { L2_TRY(x.set_if_exists(uint8_t(1))); }
        if (s.if_not_exists) { L2_TRY(x.set_if_not_exists(uint8_t(1))); }
        if (s.not_valid) { L2_TRY(x.set_not_valid(uint8_t(1))); }
        if (!s.target.empty()) { L2_TRY(x.set_target(std::string_view(s.target))); }
        if (!s.column.empty()) { L2_TRY(x.set_column(std::string_view(s.column))); }
        L2_TRY(strs(s.names, &l2w::TypeDef::set_names));
        L2_TRY(strs(s.schemas, &l2w::TypeDef::set_schemas));
        if (s.concurrently) { L2_TRY(x.set_concurrently(uint8_t(1))); }
        if (s.pos) { L2_TRY(x.set_pos(uint32_t(s.pos))); }
        return x;
    }

    // M4 B5b: a statement on objects by name as written (is_named's kinds): the AST's fields
    // of the Named form, those it has.
    std::optional<l2w::Named> named(const ast::Draft& s)
    {
        logos::writ::WritCtr& d = doc_->ctr;
        L2_LET(x, l2w::Named::make(d));
        auto strs = [&](const std::vector<std::string>& xs, auto set) -> bool {
            if (xs.empty()) return true;
            auto ns = names(xs);
            return ns && bool((x.*set)(*ns));
        };
        auto nums = [&](const auto& xs, auto set) -> bool {
            if (xs.empty()) return true;
            auto r = logos::idl::Seq<int64_t>::make(d, xs.size());
            if (!r) return false;
            for (auto v: xs) {
                if (!r->push_back(int64_t(v))) return false;
            }
            return bool((x.*set)(*r));
        };
        if (!s.name.empty()) { L2_TRY(x.set_name(std::string_view(s.name))); }
        if (!s.schema.empty()) { L2_TRY(x.set_schema_name(std::string_view(s.schema))); }
        if (s.name_pos) { L2_TRY(x.set_name_pos(uint32_t(s.name_pos))); }
        L2_TRY(strs(s.names, &l2w::Named::set_names));
        L2_TRY(strs(s.schemas, &l2w::Named::set_schemas));
        if (s.if_exists) { L2_TRY(x.set_if_exists(uint8_t(1))); }
        if (s.if_not_exists) { L2_TRY(x.set_if_not_exists(uint8_t(1))); }
        if (s.cascade) { L2_TRY(x.set_cascade(uint8_t(1))); }
        if (s.concurrently) { L2_TRY(x.set_concurrently(uint8_t(1))); }
        if (s.matview) { L2_TRY(x.set_matview(uint8_t(1))); }
        if (!s.object_kind.empty()) { L2_TRY(x.set_object_kind(std::string_view(s.object_kind))); }
        if (!s.target.empty()) { L2_TRY(x.set_target(std::string_view(s.target))); }
        if (!s.alter_op.empty()) { L2_TRY(x.set_alter_op(std::string_view(s.alter_op))); }
        L2_TRY(strs(s.values, &l2w::Named::set_values));
        if (!s.table_schema.empty()) { L2_TRY(x.set_table_schema(std::string_view(s.table_schema))); }
        if (!s.table.empty()) { L2_TRY(x.set_table(std::string_view(s.table))); }
        L2_TRY(strs(s.cols, &l2w::Named::set_cols));
        if (!s.reloptions.empty()) {
            L2_LET(ps, logos::idl::Seq<l2w::Param>::make(d, s.reloptions.size()));
            for (const auto& [k, v]: s.reloptions) {
                L2_LET(o, l2w::Param::make(d));
                L2_TRY(o.set_name(k));
                L2_TRY(o.set_value(v));
                L2_TRY(ps.push_back(o));
            }
            L2_TRY(x.set_reloptions(ps));
        }
        if (s.reloptions_pos) { L2_TRY(x.set_reloptions_pos(uint32_t(s.reloptions_pos))); }
        L2_TRY(nums(s.option_pos, &l2w::Named::set_option_pos));
        L2_TRY(nums(s.option_kinds, &l2w::Named::set_option_kinds));
        if (s.temp) { L2_TRY(x.set_temp(uint8_t(1))); }
        if (s.no_data) { L2_TRY(x.set_no_data(uint8_t(1))); }
        if (!s.part_child_schema.empty()) { L2_TRY(x.set_part_child_schema(std::string_view(s.part_child_schema))); }
        if (!s.part_child.empty()) { L2_TRY(x.set_part_child(std::string_view(s.part_child))); }
        if (!s.seq.empty()) {
            L2_LET(os, seq_opts(s.seq));
            L2_TRY(x.set_seq(os));
        }
        if (!s.db_opts.empty()) {
            L2_LET(os, logos::idl::Seq<l2w::DbOption>::make(d, s.db_opts.size()));
            for (const auto& o: s.db_opts) {
                L2_LET(y, l2w::DbOption::make(d));
                L2_TRY(y.set_name(o.name));
                if (!o.value.empty()) { L2_TRY(y.set_value(std::string_view(o.value))); }
                if (o.kind) { L2_TRY(y.set_kind(uint8_t(o.kind))); }
                if (o.pos) { L2_TRY(y.set_pos(uint32_t(o.pos))); }
                L2_TRY(os.push_back(y));
            }
            L2_TRY(x.set_db_opts(os));
        }
        if (s.pos) { L2_TRY(x.set_pos(uint32_t(s.pos))); }
        return x;
    }

    // A function's arguments as written (FnArg's): a signature's, a definition's.
    std::optional<logos::idl::Seq<l2w::FnArg>> fn_args(const std::vector<FnArgDef>& xs)
    {
        logos::writ::WritCtr& d = doc_->ctr;
        L2_LET(as, logos::idl::Seq<l2w::FnArg>::make(d, std::max<size_t>(1, xs.size())));
        for (const auto& a: xs) {
            L2_LET(y, l2w::FnArg::make(d));
            if (a.mode != 'i') { L2_TRY(y.set_mode(uint8_t(a.mode))); }
            if (a.mode_given) { L2_TRY(y.set_mode_given(uint8_t(1))); }
            if (!a.name.empty()) { L2_TRY(y.set_name(std::string_view(a.name))); }
            if (!a.type.name.empty()) {
                L2_LET(t, type(a.type));
                L2_TRY(y.set_ty(t));
            }
            if (!a.type_schema.empty()) { L2_TRY(y.set_type_schema(std::string_view(a.type_schema))); }
            if (a.def) {
                L2_LET(c, operand(a.def));
                L2_TRY(y.idl_map_.put(6, c));
            }
            if (!a.def_text.empty()) { L2_TRY(y.set_def_text(std::string_view(a.def_text))); }
            if (a.type_pos) { L2_TRY(y.set_type_pos(uint32_t(a.type_pos))); }
            if (a.pos) { L2_TRY(y.set_pos(uint32_t(a.pos))); }
            L2_TRY(as.push_back(y));
        }
        return as;
    }

    // A function's signature as written (FnSig): B5c's GRANT, B5e's.
    std::optional<l2w::FnSig> fn_sig(const FnRef& f)
    {
        logos::writ::WritCtr& d = doc_->ctr;
        L2_LET(x, l2w::FnSig::make(d));
        if (!f.schema.empty()) { L2_TRY(x.set_schema_name(std::string_view(f.schema))); }
        L2_TRY(x.set_name(f.name));
        if (f.has_args) { L2_TRY(x.set_has_args(uint8_t(1))); }
        if (!f.args.empty()) {
            L2_LET(as, fn_args(f.args));
            L2_TRY(x.set_args(as));
        }
        if (f.pos) { L2_TRY(x.set_pos(uint32_t(f.pos))); }
        return x;
    }

    // M4 B5c: a role's or a grant's statement as written (is_grant's kinds).
    std::optional<l2w::Grant> grant(const ast::Draft& s)
    {
        logos::writ::WritCtr& d = doc_->ctr;
        L2_LET(x, l2w::Grant::make(d));
        auto strs = [&](const std::vector<std::string>& xs, auto set) -> bool {
            if (xs.empty()) return true;
            auto ns = names(xs);
            return ns && bool((x.*set)(*ns));
        };
        if (!s.name.empty()) { L2_TRY(x.set_name(std::string_view(s.name))); }
        if (s.name_pos) { L2_TRY(x.set_name_pos(uint32_t(s.name_pos))); }
        L2_TRY(strs(s.names, &l2w::Grant::set_names));
        L2_TRY(strs(s.schemas, &l2w::Grant::set_schemas));
        L2_TRY(strs(s.values, &l2w::Grant::set_values));
        if (!s.target.empty()) { L2_TRY(x.set_target(std::string_view(s.target))); }
        if (!s.alter_op.empty()) { L2_TRY(x.set_alter_op(std::string_view(s.alter_op))); }
        if (s.cascade) { L2_TRY(x.set_cascade(uint8_t(1))); }
        if (!s.object_kind.empty()) { L2_TRY(x.set_object_kind(std::string_view(s.object_kind))); }
        if (s.if_exists) { L2_TRY(x.set_if_exists(uint8_t(1))); }
        if (s.grant_option) { L2_TRY(x.set_grant_option(uint8_t(1))); }
        if (!s.role_opts.empty()) {
            L2_LET(os, logos::idl::Seq<l2w::RoleOption>::make(d, s.role_opts.size()));
            for (const auto& o: s.role_opts) {
                L2_LET(y, l2w::RoleOption::make(d));
                L2_TRY(y.set_word(o.word));
                if (!o.value.empty()) { L2_TRY(y.set_value(std::string_view(o.value))); }
                if (o.null) { L2_TRY(y.set_is_null(uint8_t(1))); }
                if (!o.roles.empty()) {
                    L2_LET(ns, names(o.roles));
                    L2_TRY(y.set_roles(ns));
                }
                if (o.pos) { L2_TRY(y.set_pos(uint32_t(o.pos))); }
                L2_TRY(os.push_back(y));
            }
            L2_TRY(x.set_role_opts(os));
        }
        if (!s.privs.empty()) {
            L2_LET(ps, logos::idl::Seq<l2w::Privilege>::make(d, s.privs.size()));
            for (const auto& o: s.privs) {
                L2_LET(y, l2w::Privilege::make(d));
                L2_TRY(y.set_word(o.word));
                if (!o.cols.empty()) {
                    L2_LET(ns, names(o.cols));
                    L2_TRY(y.set_cols(ns));
                }
                if (o.pos) { L2_TRY(y.set_pos(uint32_t(o.pos))); }
                L2_TRY(ps.push_back(y));
            }
            L2_TRY(x.set_privs(ps));
        }
        if (!s.fn_refs.empty()) {
            L2_LET(fs, logos::idl::Seq<l2w::FnSig>::make(d, s.fn_refs.size()));
            for (const auto& f: s.fn_refs) {
                L2_LET(y, fn_sig(f));
                L2_TRY(fs.push_back(y));
            }
            L2_TRY(x.set_fn_refs(fs));
        }
        if (s.pos) { L2_TRY(x.set_pos(uint32_t(s.pos))); }
        return x;
    }

    // M4 B5g2: a table's parts as written, which CREATE TABLE and ALTER TABLE share.
    std::optional<l2w::KeySpec> key_spec(const std::string& name, const std::vector<std::string>& cols, const std::vector<std::string>* include)
    {
        L2_LET(x, l2w::KeySpec::make(doc_->ctr));
        if (!name.empty()) { L2_TRY(x.set_name(std::string_view(name))); }
        L2_LET(cs, names(cols));
        L2_TRY(x.set_cols(cs));
        if (include && !include->empty()) {
            L2_LET(is, names(*include));
            L2_TRY(x.set_include(is));
        }
        return x;
    }
    std::optional<l2w::LikeSpec> like_spec(const TableLike& l)
    {
        L2_LET(x, l2w::LikeSpec::make(doc_->ctr));
        if (!l.schema.empty()) { L2_TRY(x.set_schema_name(std::string_view(l.schema))); }
        if (!l.name.empty()) { L2_TRY(x.set_name(std::string_view(l.name))); }
        if (l.at) { L2_TRY(x.set_at(uint32_t(l.at))); }
        if (l.including) { L2_TRY(x.set_including(l.including)); }
        if (!l.bad_option.empty()) { L2_TRY(x.set_bad_option(std::string_view(l.bad_option))); }
        if (l.bad_pos) { L2_TRY(x.set_bad_pos(uint32_t(l.bad_pos))); }
        if (l.pos) { L2_TRY(x.set_pos(uint32_t(l.pos))); }
        return x;
    }
    std::optional<l2w::FkSpec> fk_spec(const FkDef& f)
    {
        L2_LET(x, l2w::FkSpec::make(doc_->ctr));
        auto strs = [&](const std::vector<std::string>& xs, auto set) -> bool {
            if (xs.empty()) return true;
            auto ns = names(xs);
            return ns && bool((x.*set)(*ns));
        };
        auto flag = [&](bool b, auto set) -> bool { return !b || bool((x.*set)(uint8_t(1))); };
        if (!f.name.empty()) { L2_TRY(x.set_name(std::string_view(f.name))); }
        L2_TRY(strs(f.cols, &l2w::FkSpec::set_cols));
        if (!f.schema.empty()) { L2_TRY(x.set_schema_name(std::string_view(f.schema))); }
        if (!f.table.empty()) { L2_TRY(x.set_table(std::string_view(f.table))); }
        L2_TRY(strs(f.parent_cols, &l2w::FkSpec::set_parent_cols));
        L2_TRY(x.set_match_kind(uint8_t(f.match)));
        L2_TRY(x.set_on_delete(uint8_t(f.on_delete)));
        L2_TRY(x.set_on_update(uint8_t(f.on_update)));
        L2_TRY(strs(f.delete_set_cols, &l2w::FkSpec::set_delete_set_cols));
        L2_TRY(flag(f.update_set_cols, &l2w::FkSpec::set_update_set_cols));
        L2_TRY(flag(f.deferrable, &l2w::FkSpec::set_deferrable));
        L2_TRY(flag(f.deferred, &l2w::FkSpec::set_deferred));
        L2_TRY(flag(f.not_deferrable, &l2w::FkSpec::set_not_deferrable));
        L2_TRY(flag(f.not_valid, &l2w::FkSpec::set_not_valid));
        L2_TRY(flag(f.not_enforced, &l2w::FkSpec::set_not_enforced));
        L2_TRY(flag(f.alter_deferrability, &l2w::FkSpec::set_alter_deferrability));
        L2_TRY(flag(f.alter_enforceability, &l2w::FkSpec::set_alter_enforceability));
        if (f.pos) { L2_TRY(x.set_pos(uint32_t(f.pos))); }
        return x;
    }
    std::optional<l2w::PartBySpec> part_by_spec(const PartSpecDef& p)
    {
        logos::writ::WritCtr& d = doc_->ctr;
        L2_LET(x, l2w::PartBySpec::make(d));
        if (!p.strategy.empty()) { L2_TRY(x.set_strategy(std::string_view(p.strategy))); }
        if (p.pos) { L2_TRY(x.set_pos(uint32_t(p.pos))); }
        L2_LET(ks, logos::idl::Seq<l2w::PartKeySpec>::make(d, std::max<size_t>(1, p.keys.size())));
        for (const auto& k: p.keys) {
            L2_LET(y, l2w::PartKeySpec::make(d));
            if (!k.col.empty()) { L2_TRY(y.set_col(std::string_view(k.col))); }
            L2_TRY(opt(y.idl_map_, 2, k.expr));
            if (!k.collation.empty()) { L2_TRY(y.set_collation(std::string_view(k.collation))); }
            if (!k.opclass.empty()) { L2_TRY(y.set_opclass(std::string_view(k.opclass))); }
            if (k.pos) { L2_TRY(y.set_pos(uint32_t(k.pos))); }
            L2_TRY(ks.push_back(y));
        }
        L2_TRY(x.set_keys(ks));
        return x;
    }
    std::optional<l2w::BoundSpec> bound_spec(const PartBoundDef& b)
    {
        logos::writ::WritCtr& d = doc_->ctr;
        L2_LET(x, l2w::BoundSpec::make(d));
        L2_TRY(x.set_kind(uint8_t(b.kind)));
        if (b.pos) { L2_TRY(x.set_pos(uint32_t(b.pos))); }
        if (!b.values.empty()) { L2_TRY(list(x.idl_map_, 2, b.values, 0)); }
        if (!b.lower.empty()) { L2_TRY(list(x.idl_map_, 3, b.lower, 0)); }
        if (!b.upper.empty()) { L2_TRY(list(x.idl_map_, 4, b.upper, 0)); }
        if (!b.hash.empty()) {
            L2_LET(hs, logos::idl::Seq<l2w::HashItem>::make(d, b.hash.size()));
            for (size_t i = 0; i < b.hash.size(); i++) {
                L2_LET(y, l2w::HashItem::make(d));
                L2_TRY(y.set_name(std::string_view(b.hash[i].first)));
                L2_TRY(y.set_value(b.hash[i].second.first));
                if (b.hash[i].second.second) { L2_TRY(y.set_at(uint32_t(b.hash[i].second.second))); }
                if (i < b.hash_text.size()) { L2_TRY(y.set_text(std::string_view(b.hash_text[i]))); }
                L2_TRY(hs.push_back(y));
            }
            L2_TRY(x.set_hash(hs));
        }
        return x;
    }

    // M4 B5g3: an ALTER TABLE's action as written (its `more`, the other actions, not).
    std::optional<l2w::AlterStmt> alter_stmt(const ast::Draft& s)
    {
        logos::writ::WritCtr& d = doc_->ctr;
        L2_LET(x, l2w::AlterStmt::make(d));
        auto flag = [&](bool b, auto set) -> bool { return !b || bool((x.*set)(uint8_t(1))); };
        auto text = [&](const std::string& v, auto set) -> bool { return v.empty() || bool((x.*set)(std::string_view(v))); };
        auto at = [&](Pos v, auto set) -> bool { return !v || bool((x.*set)(uint32_t(v))); };
        L2_TRY(text(s.name, &l2w::AlterStmt::set_name));
        L2_TRY(text(s.schema, &l2w::AlterStmt::set_schema_name));
        L2_TRY(flag(s.if_exists, &l2w::AlterStmt::set_if_exists));
        L2_TRY(flag(s.only, &l2w::AlterStmt::set_only));
        L2_TRY(flag(s.matview, &l2w::AlterStmt::set_matview));
        L2_TRY(text(s.alter_op, &l2w::AlterStmt::set_alter_op));
        L2_TRY(text(s.alter_text, &l2w::AlterStmt::set_alter_text));
        L2_TRY(text(s.part_child_schema, &l2w::AlterStmt::set_part_child_schema));
        L2_TRY(text(s.part_child, &l2w::AlterStmt::set_part_child));
        if (s.part_bound) {
            L2_LET(y, bound_spec(*s.part_bound));
            L2_TRY(x.set_part_bound(y));
        }
        L2_TRY(text(s.part_detach, &l2w::AlterStmt::set_part_detach));
        L2_TRY(flag(s.column_if, &l2w::AlterStmt::set_column_if));
        if (!s.columns.empty()) {
            L2_LET(cs, logos::idl::Seq<l2w::ColumnSpec>::make(d, s.columns.size()));
            for (const auto& c: s.columns) {
                L2_LET(y, column(c));
                L2_TRY(cs.push_back(y));
            }
            L2_TRY(x.set_columns(cs));
        }
        if (!s.unique_keys.empty()) {
            L2_LET(ks, logos::idl::Seq<l2w::KeySpec>::make(d, s.unique_keys.size()));
            for (size_t k = 0; k < s.unique_keys.size(); k++) {
                L2_LET(y, key_spec(k < s.key_names.size() ? s.key_names[k] : std::string(), s.unique_keys[k],
                                   k < s.key_includes.size() ? &s.key_includes[k] : nullptr));
                L2_TRY(ks.push_back(y));
            }
            L2_TRY(x.set_unique_keys(ks));
        }
        if (!s.checks.empty()) {
            L2_LET(cs, logos::idl::Seq<l2w::CheckSpec>::make(d, s.checks.size()));
            for (const auto& c: s.checks) {
                L2_LET(y, check(c));
                L2_TRY(cs.push_back(y));
            }
            L2_TRY(x.set_checks(cs));
        }
        L2_TRY(flag(s.has_pk, &l2w::AlterStmt::set_has_pk));
        if (!s.fkeys.empty()) {
            L2_LET(fs, logos::idl::Seq<l2w::FkSpec>::make(d, s.fkeys.size()));
            for (const auto& f: s.fkeys) {
                L2_LET(y, fk_spec(f));
                L2_TRY(fs.push_back(y));
            }
            L2_TRY(x.set_fkeys(fs));
        }
        L2_TRY(text(s.constraint_text, &l2w::AlterStmt::set_constraint_text));
        L2_TRY(text(s.using_index, &l2w::AlterStmt::set_using_index));
        if (s.constraint_pos) { L2_TRY(x.set_constraint_pos(uint32_t(s.constraint_pos))); }
        L2_TRY(flag(s.of_view, &l2w::AlterStmt::set_of_view));
        L2_TRY(flag(s.not_valid, &l2w::AlterStmt::set_not_valid));
        L2_TRY(text(s.column, &l2w::AlterStmt::set_column));
        L2_TRY(flag(s.cascade, &l2w::AlterStmt::set_cascade));
        L2_TRY(text(s.target, &l2w::AlterStmt::set_target));
        if (!s.reloptions.empty()) {
            L2_LET(ps, logos::idl::Seq<l2w::Param>::make(d, s.reloptions.size()));
            for (const auto& [k, v]: s.reloptions) {
                L2_LET(o, l2w::Param::make(d));
                L2_TRY(o.set_name(k));
                L2_TRY(o.set_value(v));
                L2_TRY(ps.push_back(o));
            }
            L2_TRY(x.set_reloptions(ps));
        }
        L2_TRY(at(s.reloptions_pos, &l2w::AlterStmt::set_reloptions_pos));
        L2_TRY(at(s.column_pos, &l2w::AlterStmt::set_column_pos));
        L2_TRY(at(s.type_pos, &l2w::AlterStmt::set_type_pos));
        L2_TRY(opt(x.idl_map_, 27, s.using_expr));
        L2_TRY(opt(x.idl_map_, 28, s.default_));
        if (s.identity) { L2_TRY(x.set_identity(uint8_t(s.identity))); }
        if (!s.seq.empty()) {
            L2_LET(os, seq_opts(s.seq));
            L2_TRY(x.set_seq(os));
        }
        L2_TRY(at(s.pos, &l2w::AlterStmt::set_pos));
        return x;
    }

    // M4 B5g2: CREATE TABLE as written (its AS, PARTITION OF, MATERIALIZED VIEW forms), its
    // query not (the Stmt's).
    std::optional<l2w::TableStmt> table_stmt(const ast::Draft& s)
    {
        logos::writ::WritCtr& d = doc_->ctr;
        L2_LET(x, l2w::TableStmt::make(d));
        auto flag = [&](bool b, auto set) -> bool { return !b || bool((x.*set)(uint8_t(1))); };
        if (!s.name.empty()) { L2_TRY(x.set_name(std::string_view(s.name))); }
        if (!s.schema.empty()) { L2_TRY(x.set_schema_name(std::string_view(s.schema))); }
        if (s.name_pos) { L2_TRY(x.set_name_pos(uint32_t(s.name_pos))); }
        L2_TRY(flag(s.if_not_exists, &l2w::TableStmt::set_if_not_exists));
        L2_TRY(flag(s.temp, &l2w::TableStmt::set_temp));
        L2_TRY(flag(s.unlogged, &l2w::TableStmt::set_unlogged));
        if (s.on_commit) { L2_TRY(x.set_on_commit(uint8_t(s.on_commit))); }
        if (!s.reloptions.empty()) {
            L2_LET(ps, logos::idl::Seq<l2w::Param>::make(d, s.reloptions.size()));
            for (const auto& [k, v]: s.reloptions) {
                L2_LET(o, l2w::Param::make(d));
                L2_TRY(o.set_name(k));
                L2_TRY(o.set_value(v));
                L2_TRY(ps.push_back(o));
            }
            L2_TRY(x.set_reloptions(ps));
        }
        if (s.reloptions_pos) { L2_TRY(x.set_reloptions_pos(uint32_t(s.reloptions_pos))); }
        if (!s.names.empty()) {
            L2_LET(ns, names(s.names));
            L2_TRY(x.set_names(ns));
        }
        if (!s.exec_name.empty()) { L2_TRY(x.set_exec_name(std::string_view(s.exec_name))); }
        if (!s.args.empty()) { L2_TRY(list(x.idl_map_, 12, s.args, 0)); }
        L2_TRY(flag(s.no_data, &l2w::TableStmt::set_no_data));
        L2_TRY(flag(s.matview, &l2w::TableStmt::set_matview));
        if (s.part_spec) {
            L2_LET(y, part_by_spec(*s.part_spec));
            L2_TRY(x.set_part_spec(y));
        }
        if (!s.part_parent_schema.empty()) { L2_TRY(x.set_part_parent_schema(std::string_view(s.part_parent_schema))); }
        if (!s.part_parent.empty()) { L2_TRY(x.set_part_parent(std::string_view(s.part_parent))); }
        if (s.part_parent_pos) { L2_TRY(x.set_part_parent_pos(uint32_t(s.part_parent_pos))); }
        if (s.part_bound) {
            L2_LET(y, bound_spec(*s.part_bound));
            L2_TRY(x.set_part_bound(y));
        }
        if (!s.columns.empty()) {
            L2_LET(cs, logos::idl::Seq<l2w::ColumnSpec>::make(d, s.columns.size()));
            for (const auto& c: s.columns) {
                L2_LET(y, column(c));
                L2_TRY(cs.push_back(y));
            }
            L2_TRY(x.set_columns(cs));
        }
        if (!s.likes.empty()) {
            L2_LET(ls, logos::idl::Seq<l2w::LikeSpec>::make(d, s.likes.size()));
            for (const auto& l: s.likes) {
                L2_LET(y, like_spec(l));
                L2_TRY(ls.push_back(y));
            }
            L2_TRY(x.set_likes(ls));
        }
        if (!s.unique_keys.empty()) {
            L2_LET(ks, logos::idl::Seq<l2w::KeySpec>::make(d, s.unique_keys.size()));
            for (size_t k = 0; k < s.unique_keys.size(); k++) {
                L2_LET(y, key_spec(k < s.key_names.size() ? s.key_names[k] : std::string(), s.unique_keys[k],
                                   k < s.key_includes.size() ? &s.key_includes[k] : nullptr));
                L2_TRY(ks.push_back(y));
            }
            L2_TRY(x.set_unique_keys(ks));
        }
        if (!s.dup_keys.empty()) {
            L2_LET(ks, logos::idl::Seq<l2w::KeySpec>::make(d, s.dup_keys.size()));
            for (size_t k = 0; k < s.dup_keys.size(); k++) {
                L2_LET(y, key_spec(s.dup_keys[k].first, s.dup_keys[k].second, k < s.dup_key_includes.size() ? &s.dup_key_includes[k] : nullptr));
                L2_TRY(ks.push_back(y));
            }
            L2_TRY(x.set_dup_keys(ks));
        }
        if (!s.fkeys.empty()) {
            L2_LET(fs, logos::idl::Seq<l2w::FkSpec>::make(d, s.fkeys.size()));
            for (const auto& f: s.fkeys) {
                L2_LET(y, fk_spec(f));
                L2_TRY(fs.push_back(y));
            }
            L2_TRY(x.set_fkeys(fs));
        }
        if (!s.checks.empty()) {
            L2_LET(cs, logos::idl::Seq<l2w::CheckSpec>::make(d, s.checks.size()));
            for (const auto& c: s.checks) {
                L2_LET(y, check(c));
                L2_TRY(cs.push_back(y));
            }
            L2_TRY(x.set_checks(cs));
        }
        L2_TRY(flag(s.has_pk, &l2w::TableStmt::set_has_pk));
        L2_TRY(flag(s.multiple_pk, &l2w::TableStmt::set_multiple_pk));
        if (s.multiple_pk_pos) { L2_TRY(x.set_multiple_pk_pos(uint32_t(s.multiple_pk_pos))); }
        if (s.query) {   // B6c: AS's, a materialized view's
            L2_LET(q, stmt_query(s.query));
            L2_TRY(x.idl_map_.put(29, q));
        }
        if (s.pos) { L2_TRY(x.set_pos(uint32_t(s.pos))); }
        return x;
    }

    // M4 B6d: a statement's statements (its draft's `inner`, `more`, `atomic`, in that
    // order: none has two of them), sealed, their items of this document, at its item's key
    // 41 (lib/ir/l3.logos's Statement).
    std::optional<bool> statements(logos::writ::TinyMapView& m, const ast::Draft& s)
    {
        std::vector<const Stmt*> xs;
        if (s.inner) xs.push_back(s.inner.get());
        for (const auto& x: s.more) {
            if (x) xs.push_back(x.get());
        }
        for (const auto& x: s.atomic) {
            if (x) xs.push_back(x.get());
        }
        if (xs.empty()) return true;
        logos::writ::WritCtr& d = doc_->ctr;
        L2_LET(seq, logos::idl::Seq<l2w::Statement>::make(d, xs.size()));
        for (const Stmt* x: xs) {
            L2_LET(n, l2w::Statement::make(d));
            L2_TRY(n.set_kind(uint8_t(x->kind)));
            if (!x->text.empty()) { L2_TRY(n.set_text(std::string_view(x->text))); }
            if (x->item) {
                if (x->item.m.holder() != d.holder()) return std::nullopt;   // (a sealed one's: this document's)
                L2_TRY(n.idl_map_.put(3, x->item.m.to_anyval()));
            }
            if (x->pos) { L2_TRY(n.set_pos(uint32_t(x->pos))); }
            L2_TRY(seq.push_back(n));
        }
        auto a = logos::idl::Wire<std::optional<logos::idl::Seq<l2w::Statement>>>::make(m.holder(), seq);
        if (!a) return std::nullopt;
        L2_TRY(m.put(41, *a));
        return true;
    }

    // M4 B6c: a SELECT (VALUES, TABLE) as written: its query.
    std::optional<l2w::SelectStmt> select_stmt(const ast::Draft& s)
    {
        if (!s.query) return std::nullopt;
        L2_LET(x, l2w::SelectStmt::make(doc_->ctr));
        L2_LET(q, stmt_query(s.query));
        L2_TRY(x.idl_map_.put(1, q));
        if (s.pos) { L2_TRY(x.set_pos(uint32_t(s.pos))); }
        return x;
    }

    // M4 B5g1: CREATE VIEW as written, its query not (the Stmt's).
    std::optional<l2w::ViewStmt> view_stmt(const ast::Draft& s)
    {
        logos::writ::WritCtr& d = doc_->ctr;
        L2_LET(x, l2w::ViewStmt::make(d));
        if (!s.name.empty()) { L2_TRY(x.set_name(std::string_view(s.name))); }
        if (!s.schema.empty()) { L2_TRY(x.set_schema_name(std::string_view(s.schema))); }
        if (s.name_pos) { L2_TRY(x.set_name_pos(uint32_t(s.name_pos))); }
        if (s.or_replace) { L2_TRY(x.set_or_replace(uint8_t(1))); }
        if (s.temp) { L2_TRY(x.set_temp(uint8_t(1))); }
        if (!s.cols.empty()) {
            L2_LET(ns, names(s.cols));
            L2_TRY(x.set_cols(ns));
        }
        if (!s.reloptions.empty()) {
            L2_LET(ps, logos::idl::Seq<l2w::Param>::make(d, s.reloptions.size()));
            for (const auto& [k, v]: s.reloptions) {
                L2_LET(o, l2w::Param::make(d));
                L2_TRY(o.set_name(k));
                L2_TRY(o.set_value(v));
                L2_TRY(ps.push_back(o));
            }
            L2_TRY(x.set_reloptions(ps));
        }
        if (s.reloptions_pos) { L2_TRY(x.set_reloptions_pos(uint32_t(s.reloptions_pos))); }
        if (s.query_at) { L2_TRY(x.set_query_at(s.query_at)); }
        if (s.query_end) { L2_TRY(x.set_query_end(s.query_end)); }
        if (s.query) {   // B6c
            L2_LET(q, stmt_query(s.query));
            L2_TRY(x.idl_map_.put(11, q));
        }
        if (s.pos) { L2_TRY(x.set_pos(uint32_t(s.pos))); }
        return x;
    }

    // M4 B5f: CREATE INDEX as written.
    std::optional<l2w::IndexStmt> index_stmt(const ast::Draft& s)
    {
        logos::writ::WritCtr& d = doc_->ctr;
        L2_LET(x, l2w::IndexStmt::make(d));
        auto nums = [&](const auto& xs, auto set) -> bool {
            if (xs.empty()) return true;
            auto r = logos::idl::Seq<int64_t>::make(d, xs.size());
            if (!r) return false;
            for (auto v: xs) {
                if (!r->push_back(int64_t(v))) return false;
            }
            return bool((x.*set)(*r));
        };
        auto params = [&](const std::vector<std::pair<std::string, std::string>>& ps) -> std::optional<logos::idl::Seq<l2w::Param>> {
            L2_LET(r, logos::idl::Seq<l2w::Param>::make(d, std::max<size_t>(1, ps.size())));
            for (const auto& [k, v]: ps) {
                L2_LET(o, l2w::Param::make(d));
                L2_TRY(o.set_name(k));
                L2_TRY(o.set_value(v));
                L2_TRY(r.push_back(o));
            }
            return r;
        };
        if (!s.name.empty()) { L2_TRY(x.set_name(std::string_view(s.name))); }
        if (!s.table_schema.empty()) { L2_TRY(x.set_table_schema(std::string_view(s.table_schema))); }
        if (!s.table.empty()) { L2_TRY(x.set_table(std::string_view(s.table))); }
        if (!s.cols.empty()) {
            L2_LET(ns, names(s.cols));
            L2_TRY(x.set_cols(ns));
        }
        if (!s.opclasses.empty()) {
            L2_LET(ns, names(s.opclasses));
            L2_TRY(x.set_opclasses(ns));
        }
        if (!s.opclass_params.empty()) {
            L2_LET(ls, logos::idl::Seq<l2w::ParamList>::make(d, s.opclass_params.size()));
            for (const auto& ps: s.opclass_params) {
                L2_LET(y, l2w::ParamList::make(d));
                if (!ps.empty()) {
                    L2_LET(r, params(ps));
                    L2_TRY(y.set_params(r));
                }
                L2_TRY(ls.push_back(y));
            }
            L2_TRY(x.set_opclass_params(ls));
        }
        if (!s.index_exprs.empty()) {
            std::vector<int64_t> at;
            std::vector<ExprH> given;
            for (size_t i = 0; i < s.index_exprs.size(); i++) {
                if (s.index_exprs[i]) {
                    at.push_back(int64_t(i));
                    given.push_back(s.index_exprs[i]);
                }
            }
            if (!at.empty()) {
                L2_TRY(list(x.idl_map_, 7, given, 0));
                L2_TRY(nums(at, &l2w::IndexStmt::set_expr_at));
            }
            L2_TRY(x.set_key_count(uint32_t(s.index_exprs.size())));
        }
        L2_TRY(nums(s.index_options, &l2w::IndexStmt::set_index_options));
        L2_TRY(nums(s.index_pos, &l2w::IndexStmt::set_index_pos));
        L2_TRY(nums(s.index_order_written, &l2w::IndexStmt::set_order_written));
        if (!s.index_include.empty()) {
            L2_LET(ns, names(s.index_include));
            L2_TRY(x.set_include(ns));
        }
        L2_TRY(nums(s.index_include_pos, &l2w::IndexStmt::set_include_pos));
        L2_TRY(nums(s.index_include_bad, &l2w::IndexStmt::set_include_bad));
        if (s.nulls_not_distinct) { L2_TRY(x.set_nulls_not_distinct(uint8_t(1))); }
        if (!s.object_kind.empty()) { L2_TRY(x.set_object_kind(std::string_view(s.object_kind))); }
        if (s.only) { L2_TRY(x.set_only(uint8_t(1))); }
        if (s.unique) { L2_TRY(x.set_unique(uint8_t(1))); }
        if (s.where) {
            L2_LET(v, operand(s.where));
            L2_TRY(x.idl_map_.put(19, v));
        }
        if (s.concurrently) { L2_TRY(x.set_concurrently(uint8_t(1))); }
        if (s.if_not_exists) { L2_TRY(x.set_if_not_exists(uint8_t(1))); }
        if (!s.reloptions.empty()) {
            L2_LET(r, params(s.reloptions));
            L2_TRY(x.set_reloptions(r));
        }
        if (s.reloptions_pos) { L2_TRY(x.set_reloptions_pos(uint32_t(s.reloptions_pos))); }
        if (s.pos) { L2_TRY(x.set_pos(uint32_t(s.pos))); }
        return x;
    }

    // M4 B5e2: a function's or a procedure's statement as written (is_routine's); BEGIN
    // ATOMIC's statements not (the Stmt's `atomic`).
    std::optional<l2w::Routine> routine(const ast::Draft& s)
    {
        logos::writ::WritCtr& d = doc_->ctr;
        L2_LET(x, l2w::Routine::make(d));
        if (!s.name.empty()) { L2_TRY(x.set_name(std::string_view(s.name))); }
        if (!s.schema.empty()) { L2_TRY(x.set_schema_name(std::string_view(s.schema))); }
        if (s.name_pos) { L2_TRY(x.set_name_pos(uint32_t(s.name_pos))); }
        if (s.or_replace) { L2_TRY(x.set_or_replace(uint8_t(1))); }
        if (!s.fn_refs.empty()) {
            L2_LET(fs, logos::idl::Seq<l2w::FnSig>::make(d, s.fn_refs.size()));
            for (const auto& f: s.fn_refs) {
                L2_LET(y, fn_sig(f));
                L2_TRY(fs.push_back(y));
            }
            L2_TRY(x.set_fn_refs(fs));
        }
        if (!s.object_kind.empty()) { L2_TRY(x.set_object_kind(std::string_view(s.object_kind))); }
        if (!s.alter_op.empty()) { L2_TRY(x.set_alter_op(std::string_view(s.alter_op))); }
        if (!s.target.empty()) { L2_TRY(x.set_target(std::string_view(s.target))); }
        if (s.if_exists) { L2_TRY(x.set_if_exists(uint8_t(1))); }
        if (s.cascade) { L2_TRY(x.set_cascade(uint8_t(1))); }
        if (s.fn) {
            const FnDef& f = *s.fn;
            L2_LET(y, l2w::FnSpec::make(d));
            auto num_text = [](double v) { return std::format("{}", v); };
            if (f.kind != 'f') { L2_TRY(y.set_kind(uint8_t(f.kind))); }
            if (!f.args.empty()) {
                L2_LET(as, fn_args(f.args));
                L2_TRY(y.set_args(as));
            }
            if (f.has_returns) { L2_TRY(y.set_has_returns(uint8_t(1))); }
            if (f.setof) { L2_TRY(y.set_setof(uint8_t(1))); }
            if (f.returns_table) { L2_TRY(y.set_returns_table(uint8_t(1))); }
            if (!f.ret.name.empty()) {
                L2_LET(t, type(f.ret));
                L2_TRY(y.set_ret(t));
            }
            if (!f.ret_schema.empty()) { L2_TRY(y.set_ret_schema(std::string_view(f.ret_schema))); }
            if (!f.table.empty()) {
                L2_LET(as, fn_args(f.table));
                L2_TRY(y.set_table_cols(as));
            }
            if (!f.language.empty()) { L2_TRY(y.set_language(std::string_view(f.language))); }
            if (!f.as.empty()) {
                L2_LET(ns, names(f.as));
                L2_TRY(y.set_body(ns));
            }
            if (f.body_pos) { L2_TRY(y.set_body_pos(uint32_t(f.body_pos))); }
            if (f.return_expr) {
                L2_LET(v, operand(f.return_expr));
                L2_TRY(y.idl_map_.put(12, v));
            }
            if (!f.return_text.empty()) { L2_TRY(y.set_return_text(std::string_view(f.return_text))); }
            if (f.has_atomic) { L2_TRY(y.set_has_atomic(uint8_t(1))); }
            if (f.volatility) { L2_TRY(y.set_volatility(uint8_t(f.volatility))); }
            if (f.strict) { L2_TRY(y.set_strict(uint8_t(*f.strict ? 1 : 0))); }
            if (f.definer) { L2_TRY(y.set_definer(uint8_t(*f.definer ? 1 : 0))); }
            if (f.leakproof) { L2_TRY(y.set_leakproof(uint8_t(*f.leakproof ? 1 : 0))); }
            if (!f.parallel.empty()) { L2_TRY(y.set_parallel(std::string_view(f.parallel))); }
            if (f.cost) { L2_TRY(y.set_cost(std::string_view(num_text(*f.cost)))); }
            if (f.rows) { L2_TRY(y.set_rows(std::string_view(num_text(*f.rows)))); }
            if (!f.set.empty()) {
                L2_LET(ss, logos::idl::Seq<l2w::FnSetting>::make(d, f.set.size()));
                for (const auto& [n, v]: f.set) {
                    L2_LET(z, l2w::FnSetting::make(d));
                    L2_TRY(z.set_name(n));
                    if (v) { L2_TRY(z.set_value(std::string_view(*v))); }
                    L2_TRY(ss.push_back(z));
                }
                L2_TRY(y.set_settings(ss));
            }
            if (f.window) { L2_TRY(y.set_window(uint8_t(1))); }
            if (!f.support.empty()) { L2_TRY(y.set_support(std::string_view(f.support))); }
            if (!f.atomic_text.empty()) { L2_TRY(y.set_atomic_text(std::string_view(f.atomic_text))); }
            if (f.return_pos) { L2_TRY(y.set_return_pos(uint32_t(f.return_pos))); }
            if (f.atomic_pos) { L2_TRY(y.set_atomic_pos(uint32_t(f.atomic_pos))); }
            if (!f.opt_pos.empty()) {
                std::vector<std::string> on;
                L2_LET(op, logos::idl::Seq<int64_t>::make(d, f.opt_pos.size()));
                for (const auto& [k, v]: f.opt_pos) {
                    on.push_back(k);
                    L2_TRY(op.push_back(int64_t(v)));
                }
                L2_LET(ns, names(on));
                L2_TRY(y.set_opt_names(ns));
                L2_TRY(y.set_opt_pos(op));
            }
            if (f.ret_pos) { L2_TRY(y.set_ret_pos(uint32_t(f.ret_pos))); }
            if (f.redundant) { L2_TRY(y.set_redundant(uint8_t(1))); }
            if (f.redundant_pos) { L2_TRY(y.set_redundant_pos(uint32_t(f.redundant_pos))); }
            if (f.pos) { L2_TRY(y.set_pos(uint32_t(f.pos))); }
            L2_TRY(x.set_fn_def(y));
        }
        if (s.pos) { L2_TRY(x.set_pos(uint32_t(s.pos))); }
        return x;
    }

    // M4 B5e1: a trigger's, a policy's or a COMMENT's statement as written (is_attached's).
    std::optional<l2w::Attached> attached(const ast::Draft& s)
    {
        logos::writ::WritCtr& d = doc_->ctr;
        L2_LET(x, l2w::Attached::make(d));
        auto put_expr = [&](auto& m, uint8_t k, const ExprH& e) -> bool {
            if (!e) return true;
            auto v = operand(e);
            return v && bool(m.idl_map_.put(k, *v));
        };
        if (!s.name.empty()) { L2_TRY(x.set_name(std::string_view(s.name))); }
        if (!s.schema.empty()) { L2_TRY(x.set_schema_name(std::string_view(s.schema))); }
        if (s.name_pos) { L2_TRY(x.set_name_pos(uint32_t(s.name_pos))); }
        if (s.or_replace) { L2_TRY(x.set_or_replace(uint8_t(1))); }
        if (s.cascade) { L2_TRY(x.set_cascade(uint8_t(1))); }
        if (!s.column.empty()) { L2_TRY(x.set_column(std::string_view(s.column))); }
        if (s.if_exists) { L2_TRY(x.set_if_exists(uint8_t(1))); }
        if (!s.target.empty()) { L2_TRY(x.set_target(std::string_view(s.target))); }
        if (!s.alter_op.empty()) { L2_TRY(x.set_alter_op(std::string_view(s.alter_op))); }
        if (!s.object_kind.empty()) { L2_TRY(x.set_object_kind(std::string_view(s.object_kind))); }
        if (!s.names.empty()) {
            L2_LET(ns, names(s.names));
            L2_TRY(x.set_names(ns));
        }
        if (!s.table.empty()) { L2_TRY(x.set_table(std::string_view(s.table))); }
        if (!s.table_schema.empty()) { L2_TRY(x.set_table_schema(std::string_view(s.table_schema))); }
        if (!s.values.empty()) {
            L2_LET(ns, names(s.values));
            L2_TRY(x.set_values(ns));
        }
        if (!s.fn_refs.empty()) {
            L2_LET(fs, logos::idl::Seq<l2w::FnSig>::make(d, s.fn_refs.size()));
            for (const auto& f: s.fn_refs) {
                L2_LET(y, fn_sig(f));
                L2_TRY(fs.push_back(y));
            }
            L2_TRY(x.set_fn_refs(fs));
        }
        if (s.trig) {
            const TriggerDef& t = *s.trig;
            L2_LET(y, l2w::TriggerSpec::make(d));
            if (!t.name.empty()) { L2_TRY(y.set_name(std::string_view(t.name))); }
            if (t.timing != 'b') { L2_TRY(y.set_timing(uint8_t(t.timing))); }
            if (t.events) { L2_TRY(y.set_events(uint8_t(t.events))); }
            if (!t.update_cols.empty()) {
                L2_LET(ns, names(t.update_cols));
                L2_TRY(y.set_update_cols(ns));
            }
            if (t.row) { L2_TRY(y.set_for_row(uint8_t(1))); }
            L2_TRY(put_expr(y, 6, t.when));
            if (!t.when_text.empty()) { L2_TRY(y.set_when_text(std::string_view(t.when_text))); }
            if (!t.fn_schema.empty()) { L2_TRY(y.set_fn_schema(std::string_view(t.fn_schema))); }
            if (!t.fn_name.empty()) { L2_TRY(y.set_fn_name(std::string_view(t.fn_name))); }
            if (!t.args.empty()) {
                L2_LET(ns, names(t.args));
                L2_TRY(y.set_args(ns));
            }
            if (t.constraint) { L2_TRY(y.set_is_constraint(uint8_t(1))); }
            if (t.referencing) { L2_TRY(y.set_referencing(uint8_t(1))); }
            if (!t.refs.empty()) {
                L2_LET(rs, logos::idl::Seq<l2w::TrigTable>::make(d, t.refs.size()));
                for (const auto& r: t.refs) {
                    L2_LET(z, l2w::TrigTable::make(d));
                    if (r.old) { L2_TRY(z.set_is_old(uint8_t(1))); }
                    if (r.table) { L2_TRY(z.set_is_table(uint8_t(1))); }
                    L2_TRY(z.set_name(r.name));
                    L2_TRY(rs.push_back(z));
                }
                L2_TRY(y.set_refs(rs));
            }
            if (t.from) { L2_TRY(y.set_from_table(uint8_t(1))); }
            if (t.attrs) { L2_TRY(y.set_attrs(uint8_t(1))); }
            if (t.when_pos) { L2_TRY(y.set_when_pos(uint32_t(t.when_pos))); }
            if (t.referencing_pos) { L2_TRY(y.set_referencing_pos(uint32_t(t.referencing_pos))); }
            if (t.pos) { L2_TRY(y.set_pos(uint32_t(t.pos))); }
            L2_TRY(x.set_trig(y));
        }
        if (s.policy) {
            const PolicyDef& t = *s.policy;
            L2_LET(y, l2w::PolicySpec::make(d));
            if (!t.name.empty()) { L2_TRY(y.set_name(std::string_view(t.name))); }
            if (t.permissive) { L2_TRY(y.set_permissive(uint8_t(*t.permissive ? 1 : 0))); }
            if (t.cmd != '*') { L2_TRY(y.set_cmd(uint8_t(t.cmd))); }
            if (t.roles) {
                L2_TRY(y.set_has_roles(uint8_t(1)));
                if (!t.roles->empty()) {
                    L2_LET(ns, names(*t.roles));
                    L2_TRY(y.set_roles(ns));
                }
            }
            L2_TRY(put_expr(y, 6, t.using_));
            L2_TRY(put_expr(y, 7, t.check));
            if (!t.using_text.empty()) { L2_TRY(y.set_using_text(std::string_view(t.using_text))); }
            if (!t.check_text.empty()) { L2_TRY(y.set_check_text(std::string_view(t.check_text))); }
            if (t.using_pos) { L2_TRY(y.set_using_pos(uint32_t(t.using_pos))); }
            if (t.check_pos) { L2_TRY(y.set_check_pos(uint32_t(t.check_pos))); }
            if (t.as_pos) { L2_TRY(y.set_as_pos(uint32_t(t.as_pos))); }
            if (!t.as_word.empty()) { L2_TRY(y.set_as_word(std::string_view(t.as_word))); }
            L2_TRY(x.set_policy(y));
        }
        if (s.pos) { L2_TRY(x.set_pos(uint32_t(s.pos))); }
        return x;
    }

    // A DML statement as written; none for another kind. (B4d: one written already is
    // copied, a writer's input of its reading.)
    // B6b: a statement's item copied (a writer's input of its reading).
    std::optional<l2w::Dml> dml(const Stmt& s)
    {
        if (!s.item) return std::nullopt;   // (not a DML statement: none has no item)
        return dml(*dml_value(DmlRef(s)));
    }
    std::optional<l2w::Dml> dml(const ast::Draft& s)
    {
        if (s.item) return dml(*dml_value(DmlRef::of_l2(s.item.m)));
        logos::writ::WritCtr& d = doc_->ctr;
        auto common = [&](auto& x) -> std::optional<bool> {
            // B4d: the target in the statement's item
            if (!s.schema.empty()) { L2_TRY(x.set_schema_name(std::string_view(s.schema))); }
            L2_TRY(x.set_name(s.name));
            if (!s.alias.empty()) { L2_TRY(x.set_alias(std::string_view(s.alias))); }
            if (s.only) { L2_TRY(x.set_only(uint8_t(1))); }
            if (s.name_pos) { L2_TRY(x.set_name_pos(uint32_t(s.name_pos))); }
            if (!s.with.empty()) {
                L2_LET(cs, ctes(s.with, true));
                L2_TRY(x.set_ctes(cs));
            }
            if (s.with_recursive) { L2_TRY(x.set_recursive(uint8_t(1))); }
            if (!s.returning.empty()) {
                L2_LET(is, items(s.returning));
                L2_TRY(x.set_returning(is));
            }
            if (s.pos) { L2_TRY(x.set_pos(uint32_t(s.pos))); }
            return true;
        };
        auto from_where = [&](auto& x) -> std::optional<bool> {
            if (!s.from.empty()) {
                L2_LET(rs, ranges(s.from));
                L2_TRY(x.set_ranges(rs));
            }
            L2_TRY(opt(x.idl_map_, 17, s.where));
            return true;
        };
        auto sets = [&](auto& x, const std::vector<std::pair<std::string, ExprH>>& xs, const std::vector<Pos>& ps) -> std::optional<bool> {
            if (!xs.empty()) {
                L2_LET(ss, set_items(xs));
                L2_TRY(x.set_sets(ss));
            }
            if (!ps.empty()) {
                L2_LET(p, positions(ps));
                L2_TRY(x.set_set_pos(p));
            }
            return true;
        };
        switch (s.kind) {
            case SK::insert: {
                L2_LET(x, l2w::Insert::make(d));
                L2_TRY(common(x));
                if (!s.cols.empty()) {
                    L2_LET(ns, names(s.cols));
                    L2_TRY(x.set_cols(ns));
                }
                if (!s.col_pos.empty()) {
                    L2_LET(ps, positions(s.col_pos));
                    L2_TRY(x.set_col_pos(ps));
                }
                if (!s.col_fields.empty()) {
                    L2_LET(fs, logos::idl::Seq<l2w::Names>::make(d, s.col_fields.size()));
                    for (const auto& f: s.col_fields) {
                        L2_LET(n, l2w::Names::make(d));
                        L2_LET(ns, names(f));
                        L2_TRY(n.set_names(ns));
                        L2_TRY(fs.push_back(n));
                    }
                    L2_TRY(x.set_col_fields(fs));
                }
                if (!s.col_subs.empty()) {
                    L2_LET(rs, logos::idl::Seq<l2w::Row>::make(d, s.col_subs.size()));
                    for (const auto& sub: s.col_subs) {
                        L2_LET(r, l2w::Row::make(d));
                        L2_TRY(list(r.idl_map_, 1, sub, 0));
                        L2_TRY(rs.push_back(r));
                    }
                    L2_TRY(x.set_col_subs(rs));
                }
                if (s.overriding) { L2_TRY(x.set_overriding(uint8_t(s.overriding))); }
                if (s.query) {
                    L2_LET(sq, stmt_query(s.query));
                    L2_TRY(x.idl_map_.put(9, sq));
                }
                if (s.on_conflict) {
                    L2_LET(c, conflict(*s.on_conflict));
                    L2_TRY(x.set_conflict(c));
                }
                if (s.merge_pass) { L2_TRY(x.set_pass(uint32_t(s.merge_pass))); }
                if (!s.merge_pass_qual.empty()) { L2_TRY(x.set_pass_qual(std::string_view(s.merge_pass_qual))); }
                if (!s.merge_pass_schema.empty()) { L2_TRY(x.set_pass_schema(std::string_view(s.merge_pass_schema))); }
                return l2w::Dml(x);
            }
            case SK::update: {
                L2_LET(x, l2w::Update::make(d));
                L2_TRY(common(x));
                L2_TRY(sets(x, s.sets, s.set_pos));
                L2_TRY(from_where(x));
                if (s.merge_action) { L2_TRY(x.set_merge_action(uint8_t(1))); }
                return l2w::Dml(x);
            }
            case SK::delete_: {
                L2_LET(x, l2w::Delete::make(d));
                L2_TRY(common(x));
                L2_TRY(from_where(x));
                if (s.merge_action) { L2_TRY(x.set_merge_action(uint8_t(1))); }
                return l2w::Dml(x);
            }
            case SK::merge: {
                L2_LET(x, l2w::Merge::make(d));
                L2_TRY(common(x));
                L2_TRY(from_where(x));
                L2_LET(ws, logos::idl::Seq<l2w::MergeWhen>::make(d, std::max<size_t>(1, s.merge_whens.size())));
                for (const auto& w: s.merge_whens) {
                    L2_LET(n, when(w));
                    L2_TRY(ws.push_back(n));
                }
                L2_TRY(x.set_whens(ws));
                return l2w::Dml(x);
            }
            default: return std::nullopt;
        }
    }

    // (an optional, as L2_TRY takes it: none when L2 does not hold the query)
    std::optional<bool> select(const ast::Query& q, l2w::Query& n)
    {
        logos::writ::WritCtr& d = doc_->ctr;
        if (q.distinct) { L2_TRY(n.set_distinct(uint8_t(1))); }
        if (!q.distinct_on.empty()) { L2_TRY(list(n.idl_map_, 9, q.distinct_on, 0)); }
        if (!q.items.empty()) {
            L2_LET(is, items(q.items));
            L2_TRY(n.set_items(is));
        }
        if (!q.from.empty()) {
            L2_LET(rs, ranges(q.from));
            L2_TRY(n.set_ranges(rs));
        }
        L2_TRY(opt(n.idl_map_, 12, q.where));
        if (!q.group.empty()) { L2_TRY(list(n.idl_map_, 13, q.group, 0)); }   // as parsed: none merged (L3's)
        if (!q.grouping_sets.empty()) {
            L2_LET(gs, logos::idl::Seq<l2w::GroupingSet>::make(d, q.grouping_sets.size()));
            for (const auto& set: q.grouping_sets) {
                L2_LET(g, l2w::GroupingSet::make(d));
                L2_LET(is, logos::idl::Seq<l2w::Ordinal>::make(d, std::max<size_t>(1, set.size())));
                for (int i: set) {
                    if (i < 0 || size_t(i) >= q.group.size()) return std::nullopt;
                    L2_LET(o, l2w::Ordinal::make(d));
                    L2_TRY(o.set_n(int32_t(i)));
                    L2_TRY(is.push_back(o));
                }
                L2_TRY(g.set_items(is));
                L2_TRY(gs.push_back(g));
            }
            L2_TRY(n.set_grouping_sets(gs));
        }
        L2_TRY(opt(n.idl_map_, 15, q.having));
        if (!q.windows.empty()) {
            L2_LET(ws, logos::idl::Seq<l2w::WindowDef>::make(d, q.windows.size()));
            for (const auto& [name, w]: q.windows) {
                if (!w) return std::nullopt;
                L2_LET(x, window(*w, name));
                L2_TRY(ws.push_back(x));
            }
            L2_TRY(n.set_windows(ws));
        }
        return true;
    }

    std::optional<logos::idl::Seq<l2w::JsonTableCol>> json_table_cols(const std::vector<JsonTableCol>& cs)
    {
        logos::writ::WritCtr& d = doc_->ctr;
        L2_LET(r, logos::idl::Seq<l2w::JsonTableCol>::make(d, std::max<size_t>(1, cs.size())));
        for (const auto& c: cs) {
            L2_LET(x, l2w::JsonTableCol::make(d));
            L2_TRY(x.set_kind(uint8_t(c.kind)));
            if (!c.name.empty()) { L2_TRY(x.set_name(std::string_view(c.name))); }
            if (c.fn || c.call) {   // a writer's input (its holes no L2 operand), or an L2 one's copy
                const ast::Expr v = c.fn ? *c.fn : node_value(*c.call, nullptr);
                L2_LET(f, json(v, true));
                L2_TRY(placed(f, v));
                L2_TRY(x.idl_map_.put(3, f.to_anyval()));
            }
            if (!c.path.empty()) { L2_TRY(x.set_path(std::string_view(c.path))); }
            if (c.kind == JsonTableCol::K::nested) {
                L2_LET(sub, json_table_cols(c.cols));
                L2_TRY(x.set_cols(sub));
            }
            if (c.pos) { L2_TRY(x.set_pos(uint32_t(c.pos))); }
            if (c.path_pos) { L2_TRY(x.set_path_pos(uint32_t(c.path_pos))); }
            L2_TRY(r.push_back(x));
        }
        return r;
    }

    // JSON_TABLE as written (JsonTable).
    std::optional<l2w::Range> json_table(const ast::TableRef& t)
    {
        logos::writ::WritCtr& d = doc_->ctr;
        const JsonTable& jt = *t.jtable;
        if (!jt.context || !jt.path) return std::nullopt;
        L2_LET(x, l2w::JsonTableRange::make(d));
        L2_TRY(opt(x.idl_map_, 1, jt.context));
        L2_LET(f, json_format(jt.format));
        L2_TRY(x.set_format(f));
        L2_TRY(opt(x.idl_map_, 3, jt.path));
        if (!jt.path_name.empty()) { L2_TRY(x.set_path_name(std::string_view(jt.path_name))); }
        if (!jt.names.empty()) {
            L2_LET(ns, names(jt.names));
            L2_TRY(x.set_names(ns));
        }
        if (!jt.passing.empty()) { L2_TRY(list(x.idl_map_, 6, jt.passing, 0)); }
        if (!jt.formats.empty()) {
            L2_LET(fs, logos::idl::Seq<l2w::JsonFormat>::make(d, jt.formats.size()));
            for (const auto& jf: jt.formats) {
                L2_LET(y, l2w::JsonFormat::make(d));
                if (jf.json) { L2_TRY(y.set_json(uint8_t(1))); }
                if (!jf.encoding.empty()) { L2_TRY(y.set_encoding(std::string_view(jf.encoding))); }
                if (jf.pos) { L2_TRY(y.set_pos(uint32_t(jf.pos))); }
                if (jf.enc_pos) { L2_TRY(y.set_enc_pos(uint32_t(jf.enc_pos))); }
                L2_TRY(fs.push_back(y));
            }
            L2_TRY(x.set_formats(fs));
        }
        L2_LET(oe, json_behavior(jt.on_error));
        L2_TRY(x.set_on_error(oe));
        L2_LET(cs, json_table_cols(jt.cols));
        L2_TRY(x.set_cols(cs));
        if (!t.alias.empty()) { L2_TRY(x.set_alias(std::string_view(t.alias))); }
        if (!t.col_aliases.empty()) {
            L2_LET(ns, names(t.col_aliases));
            L2_TRY(x.set_col_aliases(ns));
        }
        if (t.pos) { L2_TRY(x.set_pos(uint32_t(t.pos))); }
        if (jt.name_pos) { L2_TRY(x.set_name_pos(uint32_t(jt.name_pos))); }
        return l2w::Range(x);
    }

    // A range as written: a relation by its name (RelName: the binder tells a table, a
    // view, a WITH query apart), a subquery, a join, a function.
    std::optional<l2w::Range> range(const ast::TableRef& t)
    {
        logos::writ::WritCtr& d = doc_->ctr;
        auto aliases = [&](auto& x) -> std::optional<bool> {
            if (!t.alias.empty()) { L2_TRY(x.set_alias(std::string_view(t.alias))); }
            if (!t.col_aliases.empty()) {
                L2_LET(ns, names(t.col_aliases));
                L2_TRY(x.set_col_aliases(ns));
            }
            if (t.pos) { L2_TRY(x.set_pos(uint32_t(t.pos))); }
            return true;
        };
        // A column definition list of a table, a subquery, a join: the binder's syntax error
        // (PB1), an AST's (L2 holds a function's alone).
        if (t.has_col_defs && t.kind != ast::TableRef::K::function) return std::nullopt;
        switch (t.kind) {
            case ast::TableRef::K::table: {
                L2_LET(x, l2w::RelName::make(d));
                if (!t.schema.empty()) { L2_TRY(x.set_schema_name(std::string_view(t.schema))); }
                L2_TRY(x.set_name(t.name));
                L2_TRY(aliases(x));
                if (t.only) { L2_TRY(x.set_only(uint8_t(1))); }
                if (t.name_end) { L2_TRY(x.set_name_end(uint32_t(t.name_end))); }
                return l2w::Range(x);
            }
            case ast::TableRef::K::subquery: {
                if (!t.query) return std::nullopt;
                L2_LET(x, l2w::QueryRange::make(d));
                L2_LET(sq, query(*t.query));
                L2_TRY(x.set_query(sq));
                L2_TRY(aliases(x));
                if (t.lateral) { L2_TRY(x.set_lateral(uint8_t(1))); }
                if (!t.schema.empty()) { L2_TRY(x.set_schema_name(std::string_view(t.schema))); }
                return l2w::Range(x);
            }
            case ast::TableRef::K::join: {
                if (!t.left || !t.right) return std::nullopt;
                L2_LET(x, l2w::JoinRange::make(d));
                L2_TRY(x.set_kind(uint8_t(t.join)));
                L2_LET(l, range(*t.left));
                L2_LET(r, range(*t.right));
                L2_TRY(x.set_lhs(l));
                L2_TRY(x.set_rhs(r));
                L2_TRY(opt(x.idl_map_, 4, t.on));
                if (!t.using_cols.empty()) {
                    L2_LET(us, names(t.using_cols));
                    L2_TRY(x.set_using_cols(us));
                }
                if (t.natural) { L2_TRY(x.set_natural(uint8_t(1))); }
                L2_TRY(aliases(x));
                return l2w::Range(x);
            }
            case ast::TableRef::K::program: {
                if (!t.program) return std::nullopt;
                const ast::Program& p = *t.program;
                L2_LET(x, l2w::ProgramRange::make(d));
                L2_TRY(x.set_text(std::string_view(p.text)));
                L2_LET(is, logos::idl::Seq<l2w::ProgramInput>::make(d, std::max<size_t>(1, p.inputs.size())));
                for (const auto& in: p.inputs) {
                    if (!in.query) return std::nullopt;
                    L2_LET(i, l2w::ProgramInput::make(d));
                    L2_LET(sq, query(*in.query));
                    L2_TRY(i.set_query(sq));
                    L2_TRY(i.set_words(std::string_view(in.words)));
                    L2_TRY(is.push_back(i));
                }
                L2_TRY(x.set_inputs(is));
                L2_LET(cs, names(p.cols));
                L2_TRY(x.set_cols(cs));
                L2_TRY(x.set_kinds(std::string_view(p.kinds)));
                L2_TRY(aliases(x));
                if (p.text_at) { L2_TRY(x.set_text_at(uint32_t(p.text_at))); }
                if (p.quote) { L2_TRY(x.set_quote(p.quote)); }
                return l2w::Range(x);
            }
            case ast::TableRef::K::function: {
                if (t.jtable) return json_table(t);
                L2_LET(f, l2w::Func::make(d));
                L2_TRY(f.set_name(t.name));
                L2_TRY(list(f.idl_map_, 2, t.args, 0));
                if (!t.arg_names.empty()) {
                    L2_LET(ns, names(t.arg_names));
                    L2_TRY(f.set_arg_names(ns));
                }
                if (std::ranges::any_of(t.arg_name_pos, [](Pos p) { return p != 0; })) {
                    L2_LET(ps, logos::idl::Seq<int64_t>::make(d, t.arg_name_pos.size()));
                    for (Pos p: t.arg_name_pos) { L2_TRY(ps.push_back(int64_t(p))); }
                    L2_TRY(f.set_arg_name_pos(ps));
                }
                if (t.variadic >= 0) { L2_TRY(f.set_variadic(int32_t(t.variadic))); }
                if (t.fn_rid) { L2_TRY(f.set_fn_rid(t.fn_rid)); }   // S9
                L2_LET(x, l2w::FuncRange::make(d));
                L2_TRY(x.set_call(f));
                if (!t.schema.empty()) { L2_TRY(x.set_schema_name(std::string_view(t.schema))); }
                L2_TRY(aliases(x));
                L2_LET(cs, logos::idl::Seq<l2w::Name>::make(d, 1));
                L2_TRY(x.set_cols(cs));
                if (t.has_col_defs) {
                    L2_LET(ds, logos::idl::Seq<l2w::ColDefName>::make(d, std::max<size_t>(1, t.col_defs.size())));
                    for (const auto& cd: t.col_defs) {
                        L2_LET(c, l2w::ColDefName::make(d));
                        L2_TRY(c.set_name(cd.name));
                        L2_LET(ty, type(cd.type));
                        L2_TRY(c.set_ty(ty));
                        L2_TRY(ds.push_back(c));
                    }
                    L2_TRY(x.set_col_defs(ds));
                }
                if (t.ordinality) { L2_TRY(x.set_ordinality(uint8_t(1))); }
                if (t.lateral) { L2_TRY(x.set_lateral(uint8_t(1))); }
                if (t.name_end) { L2_TRY(x.set_name_end(uint32_t(t.name_end))); }
                if (t.col_defs_pos) { L2_TRY(x.set_col_defs_pos(uint32_t(t.col_defs_pos))); }
                return l2w::Range(x);
            }
        }
        return std::nullopt;
    }
#undef L2_TRY
#undef L2_LET

private:
    DocP doc_;
    bool borrows_ = false;
    bool deep_ = false;
};

// B2c3d: a node a maker makes alone (an edit's, a definition's): an L2 item of a small
// document of its own where L2 holds it (its operands' documents kept), else an AST node.
inline ExprH make_node(ast::Expr&& e)
{
    L2Writer w;
    w.exchange(L2Writer::fresh(256));
    return w.finish(std::move(e));
}

// M4 B5g3: an ALTER TABLE action's AST fields, its item made (the parse's seal, seal_alter).
inline void clear_alter_fields(ast::Draft& s)
{
    s.name.clear();
    s.schema.clear();
    s.if_exists = s.only = s.matview = s.column_if = s.has_pk = s.not_valid = s.cascade = false;
    s.alter_op.clear();
    s.alter_text.clear();
    s.part_child_schema.clear();
    s.part_child.clear();
    s.part_bound = nullptr;
    s.part_detach.clear();
    s.columns.clear();
    s.unique_keys.clear();
    s.key_names.clear();
    s.key_includes.clear();
    s.checks.clear();
    s.fkeys.clear();
    s.constraint_text.clear();
    s.using_index.clear();
    s.column.clear();
    s.target.clear();
    s.reloptions.clear();
    s.reloptions_pos = s.column_pos = s.type_pos = {};
    s.using_expr = nullptr;
    s.default_ = nullptr;
    s.identity = {};
    s.seq.clear();
}

// M4 B5g3: an ALTER TABLE action made or changed by the engine (alter_unsealed's) written
// as its item, in a document of its own.
inline StmtP seal_alter(const ast::Draft& d)
{
    L2Writer w;
    w.exchange(L2Writer::fresh(512));
    auto u = w.alter_stmt(d);
    if (!u) std::terminate();   // out of memory
    auto r = std::make_shared<Stmt>(static_cast<const Stmt&>(d));
    r->item = StmtH{u->idl_map_.borrow(), w.document()};
    return r;
}

// M4 B6e2: a maker's query (its AST the writer's input) written in a document of its own
// (a deep writer's: its operands copied) and read as an L2 query, as the parse's is; none
// when L2 does not hold it. The handle keeps the document: keep it as long as what was
// bound of it (a plan).
inline QueryH written_query(const ast::Query& q)
{
    auto w = L2Writer::deep(L2Writer::fresh());
    if (!w.document()) return {};
    auto n = w.query(q);
    if (!n) return {};
    return QueryH::l2(w.document(), QueryRef::of_l2(n->idl_map_.borrow()));
}

// S9: a SELECT of a query made or read back, as a statement (`text`: its text); none when L2
// does not hold it.
inline StmtP select_statement(const QueryH& q, std::string text)
{
    auto w = L2Writer::deep(L2Writer::fresh(512));
    if (!w.document()) return nullptr;
    ast::Draft d;
    d.kind = SK::select;
    d.query = q;
    d.text = std::move(text);
    auto u = w.select_stmt(d);
    if (!u) return nullptr;
    auto r = std::make_shared<Stmt>(static_cast<const Stmt&>(d));
    r->item = StmtH{u->idl_map_.borrow(), w.document()};
    return r;
}

}   // namespace memoria::sql
