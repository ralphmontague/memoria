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
// are L2 items, else as an AST node over them. The items are l3.cpp's Writer's L2 form
// (the laws hold the two alike). An operand may be an item of another document: reads
// follow pointers, and the writer's document keeps the operand's (B2c3d: its handle's
// `doc()`); a borrowed operand (no `doc()`: the binder's statement, which outlives the
// binder) only for a writer made to borrow (ExprBuilder's).
#pragma once

#include <memoria/sql/ast.hpp>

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

    // e finished: an L2 item when L2 holds it, its operands items (a document made if
    // none yet); else an AST node.
    ExprH finish(ast::Expr&& e)
    {
        if (!doc_) doc_ = fresh();
        if (doc_) {
            if (auto m = write(e)) return ExprH::l2(doc_, ExprRef::of_l2(m->borrow()));
        }
        return std::make_shared<ast::Expr>(std::move(e));
    }

    template <typename T>
    static bool put(logos::writ::TinyMapView m, uint8_t k, const T& v) noexcept
    {
        auto a = logos::idl::Wire<T>::make(m.holder(), v);
        if (!a) return false;
        if (a->is_null()) {
            m.remove(k);
            return true;
        }
        return bool(m.put(k, *a));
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
        if (e.query || e.over || e.json || !e.agg_order.empty() || e.within_group) return std::nullopt;
        for (const auto& a: e.args) {
            if (!fits(a)) return std::nullopt;
        }
        if (!fits(e.else_) || !fits(e.filter)) return std::nullopt;
        auto m = item(e);
        if (!m) return std::nullopt;
        if (e.pos) { L2_TRY(put(*m, 40, std::optional<uint32_t>(uint32_t(e.pos)))); }
        if (e.parens && e.kind != ast::EK::subscript) { L2_TRY(put(*m, 41, std::optional<uint8_t>(1))); }
        return m;
    }

    // An operand an item may take: an L2 item of this document, of another it keeps, or
    // borrowed (a borrowing writer's).
    bool fits(const ExprH& a)
    {
        if (!a) return true;
        if (!a->is_l2()) return false;
        if (borrows_ || a->l2_map().holder() == doc_->ctr.holder()) return true;   // a borrowing writer's: the statement keeps them
        if (!a.doc()) return false;
        doc_->keep(a.doc());
        return true;
    }

    static logos::writ::AnyVal av(const ExprH& h) noexcept { return h->l2_map().to_anyval(); }

    // Operand i, present (L2 holds no expression without its operand).
    bool arg(logos::writ::TinyMapView& m, uint8_t k, const ast::Expr& e, size_t i) noexcept
    {
        if (i >= e.args.size() || !e.args[i]) return false;
        return bool(m.put(k, av(e.args[i])));
    }
    bool opt(logos::writ::TinyMapView& m, uint8_t k, const ExprH& x) noexcept
    {
        if (!x) return true;
        return bool(m.put(k, av(x)));
    }
    bool list(logos::writ::TinyMapView& m, uint8_t k, const std::vector<ExprH>& xs, size_t from) noexcept
    {
        auto a = doc_->ctr.make_array(std::max<size_t>(1, xs.size() - std::min(from, xs.size())));
        if (!a) return false;
        for (size_t i = from; i < xs.size(); i++) {
            if (!xs[i] || !a->push_back(av(xs[i]))) return false;
        }
        return bool(m.put(k, a->to_anyval()));
    }

    std::optional<logos::writ::TinyMapView> item(const ast::Expr& e)
    {
        logos::writ::WritCtr& d = doc_->ctr;
        switch (e.kind) {
            case ast::EK::literal: {
                L2_LET(n, l2w::Lit::make(d));
                L2_TRY(n.set_kind(uint8_t(e.lit)));
                L2_TRY(n.set_text(text(e.text)));
                return n.idl_map_;
            }
            case ast::EK::column: {
                L2_LET(n, l2w::ColName::make(d));
                L2_TRY(n.set_qual(text(e.qual)));
                L2_TRY(n.set_name(e.text));
                L2_TRY(n.set_star(flag(e.star)));
                return n.idl_map_;
            }
            case ast::EK::param: {
                L2_LET(n, l2w::ParamRef::make(d));
                L2_TRY(n.set_n(int32_t(e.param)));
                return n.idl_map_;
            }
            case ast::EK::default_: {
                L2_LET(n, l2w::DefaultExpr::make(d));
                return n.idl_map_;
            }
            case ast::EK::unary: {
                L2_LET(n, l2w::Unary::make(d));
                L2_TRY(n.set_op(e.op));
                L2_TRY(arg(n.idl_map_, 2, e, 0));
                return n.idl_map_;
            }
            case ast::EK::binary: {
                L2_LET(n, l2w::Binary::make(d));
                L2_TRY(n.set_op(e.op));
                L2_TRY(arg(n.idl_map_, 2, e, 0));
                L2_TRY(arg(n.idl_map_, 3, e, 1));
                return n.idl_map_;
            }
            case ast::EK::func: {
                // UPDATE's targets ("\x01array_set", ...: a control character first): B4's.
                if (!e.op.empty() && uint8_t(e.op[0]) < 0x20) return std::nullopt;
                L2_LET(n, l2w::Func::make(d));
                L2_TRY(n.set_name(e.op));
                L2_TRY(list(n.idl_map_, 2, e.args, 0));
                L2_TRY(n.set_distinct(flag(e.distinct)));
                L2_TRY(n.set_star(flag(e.star)));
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
                L2_TRY(n.set_sql_syntax(flag(e.sql_syntax)));
                if (std::ranges::any_of(e.arg_name_pos, [](ast::Pos p) { return p != 0; })) {
                    L2_LET(ps, logos::idl::Seq<int64_t>::make(d, e.arg_name_pos.size()));
                    for (ast::Pos p: e.arg_name_pos) { L2_TRY(ps.push_back(int64_t(p))); }
                    L2_TRY(n.set_arg_name_pos(ps));
                }
                L2_TRY(n.set_qual(text(e.qual)));
                L2_TRY(opt(n.idl_map_, 9, e.filter));
                return n.idl_map_;
            }
            case ast::EK::case_: {
                L2_LET(n, l2w::Case::make(d));
                if (!e.args.empty()) { L2_TRY(opt(n.idl_map_, 1, e.args[0])); }
                L2_TRY(list(n.idl_map_, 2, e.args, 1));
                L2_TRY(opt(n.idl_map_, 3, e.else_));
                return n.idl_map_;
            }
            case ast::EK::cast: {
                L2_LET(n, l2w::Cast::make(d));
                L2_TRY(arg(n.idl_map_, 1, e, 0));
                L2_LET(t, l2w::TypeRef::make(d));
                L2_TRY(t.set_name(e.type.name));
                if (e.type.m1 >= 0) { L2_TRY(t.set_m1(e.type.m1)); }
                if (e.type.m2 != ast::NoMod) { L2_TRY(t.set_m2(e.type.m2)); }
                L2_TRY(t.set_collation(text(e.type.collation)));
                if (e.type.pos) { L2_TRY(t.set_pos(uint32_t(e.type.pos))); }
                if (e.type.coll_pos) { L2_TRY(t.set_coll_pos(uint32_t(e.type.coll_pos))); }
                L2_TRY(n.set_ty(t));
                if (e.op_pos) { L2_TRY(n.set_op_pos(uint32_t(e.op_pos))); }
                return n.idl_map_;
            }
            case ast::EK::is: {
                L2_LET(n, l2w::Is::make(d));
                L2_TRY(arg(n.idl_map_, 1, e, 0));
                L2_TRY(n.set_what(e.op));
                if (e.args.size() > 1) { L2_TRY(opt(n.idl_map_, 3, e.args[1])); }
                L2_TRY(n.set_negated(flag(e.negated)));
                return n.idl_map_;
            }
            case ast::EK::between: {
                L2_LET(n, l2w::Between::make(d));
                L2_TRY(arg(n.idl_map_, 1, e, 0));
                L2_TRY(arg(n.idl_map_, 2, e, 1));
                L2_TRY(arg(n.idl_map_, 3, e, 2));
                L2_TRY(n.set_negated(flag(e.negated)));
                L2_TRY(n.set_symmetric(flag(e.symmetric)));
                return n.idl_map_;
            }
            case ast::EK::in_list: {
                L2_LET(n, l2w::InList::make(d));
                L2_TRY(arg(n.idl_map_, 1, e, 0));
                L2_TRY(list(n.idl_map_, 2, e.args, 1));
                L2_TRY(n.set_negated(flag(e.negated)));
                return n.idl_map_;
            }
            case ast::EK::like: {
                L2_LET(n, l2w::Like::make(d));
                L2_TRY(n.set_op(e.op));
                L2_TRY(arg(n.idl_map_, 2, e, 0));
                L2_TRY(arg(n.idl_map_, 3, e, 1));
                if (e.args.size() > 2) { L2_TRY(opt(n.idl_map_, 4, e.args[2])); }
                L2_TRY(n.set_negated(flag(e.negated)));
                return n.idl_map_;
            }
            case ast::EK::row: {
                L2_LET(n, l2w::Row::make(d));
                L2_TRY(list(n.idl_map_, 1, e.args, 0));
                L2_TRY(n.set_bare(flag(e.parens && e.args.size() > 1)));
                return n.idl_map_;
            }
            case ast::EK::array: {
                L2_LET(n, l2w::Array::make(d));
                L2_TRY(list(n.idl_map_, 1, e.args, 0));
                return n.idl_map_;
            }
            case ast::EK::subscript: {
                L2_LET(n, l2w::Subscript::make(d));
                L2_TRY(arg(n.idl_map_, 1, e, 0));
                if (e.args.size() > 1) { L2_TRY(opt(n.idl_map_, 2, e.args[1])); }
                if (e.args.size() > 2) { L2_TRY(opt(n.idl_map_, 3, e.args[2])); }
                L2_TRY(n.set_slice(flag(e.star)));
                L2_TRY(n.set_parens(flag(e.parens)));
                return n.idl_map_;
            }
            case ast::EK::any_array: {
                L2_LET(n, l2w::AnyArray::make(d));
                L2_TRY(n.set_op(e.op));
                L2_TRY(arg(n.idl_map_, 2, e, 0));
                L2_TRY(arg(n.idl_map_, 3, e, 1));
                L2_TRY(n.set_all(flag(e.text == "all")));
                return n.idl_map_;
            }
            case ast::EK::field: {
                L2_LET(n, l2w::Field::make(d));
                L2_TRY(arg(n.idl_map_, 1, e, 0));
                L2_TRY(n.set_name(e.text));
                if (e.star) { L2_TRY(n.set_star(uint32_t(1))); }
                return n.idl_map_;
            }
            case ast::EK::collate: {
                L2_LET(n, l2w::Collate::make(d));
                L2_TRY(arg(n.idl_map_, 1, e, 0));
                L2_TRY(n.set_name(e.text));
                return n.idl_map_;
            }
            default: return std::nullopt;   // a query's, SQL/JSON's: B3's
        }
    }
#undef L2_TRY
#undef L2_LET

private:
    DocP doc_;
    bool borrows_ = false;
};

// B2c3d: a node a maker makes alone (an edit's, a definition's): an L2 item of a small
// document of its own where L2 holds it (its operands' documents kept), else an AST node.
inline ExprH make_node(ast::Expr&& e)
{
    L2Writer w;
    w.exchange(L2Writer::fresh(256));
    return w.finish(std::move(e));
}

}   // namespace memoria::sql
