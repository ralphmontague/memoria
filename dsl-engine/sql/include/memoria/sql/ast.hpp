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

// A parsed statement (Stmt: its kind, text, place, L2 item) and the readings of an
// expression (ExprRef, ExprH); the readers of queries, DML and the other statements
// (query_ref.hpp, dml_ref.hpp, stmt_ref.hpp) are included at the end. B6e3b: the AST's
// nodes, the writer's input, are lib/ir/ast.hpp's (until B6e4 removes this header).

#pragma once

#include <cassert>
#include <cstddef>
#include <exception>
#include <initializer_list>
#include <cstdint>
#include <logos/idl/runtime.hpp>
#include <logos/writ/view.hpp>
#include <memoria/sql/statement.hpp>
#include <memoria/sql/kinds.hpp>
#include <format>
#include <memory>
#include <optional>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace memoria::sql::ast {

// M4 B6e1: kinds.hpp's, named here too until B6e4.
using sql::Pos;
using sql::NoMod;
using sql::TypeName;
using sql::EK;
using sql::Lit;
using sql::BoundKind;
using sql::FrameMode;
using sql::JoinKind;
using sql::SetOp;
using sql::TrigInsert;
using sql::TrigDelete;
using sql::TrigUpdate;
using sql::TrigTruncate;
using sql::LikeDefaults;
using sql::LikeConstraints;
using sql::LikeIndexes;
using sql::LikeIdentity;
using sql::LikeGenerated;

// B6e3b: the AST's nodes are the writer's input, lib/ir/ast.hpp's; the readers' values
// (memoria/sql/defs.hpp's) name a node only by a pointer.
struct Expr;
struct Draft;

}   // namespace memoria::sql::ast

namespace memoria::sql {

class ExprH;

// An expression's name or text as ExprRef gives it: a string_view (L2's strings are the
// document's) that reads as a std::string where the code it replaced kept one (a copy, a
// concatenation, a std::format argument).
struct TextRef: std::string_view {
    using std::string_view::string_view;
    TextRef(std::string_view s) noexcept: std::string_view(s) {}
    operator std::string() const { return std::string(std::string_view(*this)); }

    friend std::string operator+(const char* a, TextRef b) { return std::string(a).append(b); }
    friend std::string operator+(TextRef a, const char* b) { return std::string(a).append(b); }
    friend std::string operator+(char a, TextRef b) { return std::string(1, a).append(b); }
    friend std::string operator+(TextRef a, char b) { return std::string(a) += b; }
    friend std::string operator+(const std::string& a, TextRef b) { return std::string(a).append(b); }
    friend std::string operator+(std::string&& a, TextRef b) { return std::move(a.append(b)); }
    friend std::string operator+(TextRef a, const std::string& b) { return std::string(a).append(b); }
    friend std::string operator+(TextRef a, TextRef b) { return std::string(a).append(b); }
};

// M4 B2c2: an L2 node's schema codes and the keys ExprRef reads (lib/ir/l3.logos; a test
// holds them to the generated views', sql_l2_test.cpp).
namespace l2 {
using Map = logos::writ::TinyMapRef;
namespace code {
inline constexpr uint64_t Lit = 0x3000000000001ull, Unary = 0x3000000000003ull, Binary = 0x3000000000004ull,
                          Func = 0x3000000000005ull, Case = 0x3000000000007ull, Cast = 0x3000000000008ull,
                          Is = 0x300000000000aull, Between = 0x300000000000bull, InList = 0x300000000000cull,
                          Like = 0x300000000000dull, Row = 0x300000000000eull, Array = 0x300000000000full,
                          Subscript = 0x3000000000010ull, AnyArray = 0x3000000000011ull, Field = 0x3000000000012ull,
                          Collate = 0x3000000000013ull, Json = 0x3000000000014ull, SubLink = 0x300000000001aull,
                          ColName = 0x300000000001eull, ParamRef = 0x300000000001full, DefaultExpr = 0x3000000000023ull;
}
inline constexpr uint8_t Pos = 40, Parens = 41, OpPos = 42;

inline Map child(Map m, uint8_t k) noexcept { return Map(m.get(k), m.holder()); }
inline bool has(Map m, uint8_t k) noexcept { return !m.get(k).is_null(); }
inline std::string_view str(Map m, uint8_t k) noexcept
{
    const auto v = m.get(k);
    return v.is_null() ? std::string_view() : logos::idl::Wire<std::string_view>::read(v, m.holder());
}
template <typename T>
T num(Map m, uint8_t k, T d) noexcept
{
    const auto v = m.get(k);
    return v.is_null() ? d : logos::idl::Wire<T>::read(v, m.holder());
}
inline logos::writ::ArrayRef seq(Map m, uint8_t k) noexcept { return logos::writ::ArrayRef(m.get(k), m.holder()); }
}   // namespace l2

// M4 B2a (docs/sql-binder-writ-design.md, "B2's reading interface"): the binder's
// reading of an expression. ExprRef has ast::Expr's fields as accessors of the same
// names; it borrows (the statement, or the document, outlives it). B2c4d: it reads an L2
// node (`of_l2`) only: its accessors read the item's fields, args() its operands in
// ast::Expr's order (a writer's input's: ast::Expr, L2Writer's).
// query_ref.hpp's (included at this file's end): what ExprRef's query(), over() and
// agg_order() are.
struct JsonClause;   // defs.hpp's
class QueryRef;
class WindowRef;
class SortRef;
template <typename R>
class RefList;
using Sorts = RefList<SortRef>;

class ExprRef {
public:
    ExprRef() = default;
    // B2c4d: an L2 node's reading only (a writer's input is no expression).
    ExprRef(const ast::Expr&) = delete("B2c4d: an ExprRef reads an L2 node: finish an ast::Expr with a writer (L2Writer::finish, make_node)");
    static ExprRef of_l2(l2::Map m) noexcept
    {
        ExprRef r;
        r.m_ = m;
        return r;
    }

    explicit operator bool() const noexcept { return !m_.is_null(); }
    // A handle's address is not the expression's identity (a map keyed by &e would key
    // by the handle): id() is.
    void operator&() const = delete("an ExprRef's identity is id(), not its address");
    // Identity: the binder's maps of expressions key by it.
    const void* id() const noexcept { return m_.ptr(); }
    friend bool operator==(ExprRef a, ExprRef b) noexcept { return a.id() == b.id(); }
    // Whether it is an L2 node (no ast()).
    bool is_l2() const noexcept { return !m_.is_null(); }
    l2::Map l2_map() const noexcept { return m_; }

    // An absent operand (a CASE without an operand, an open slice's bound) is a null one.
    class Args {
    public:
        class iterator {
        public:
            using value_type = ExprRef;
            using difference_type = std::ptrdiff_t;
            iterator() = default;
            iterator(const Args* a, size_t i) noexcept: a_(a), i_(i) {}
            ExprRef operator*() const noexcept { return (*a_)[i_]; }
            iterator& operator++() noexcept
            {
                ++i_;
                return *this;
            }
            iterator operator++(int) noexcept
            {
                auto r = *this;
                ++i_;
                return r;
            }
            friend bool operator==(iterator a, iterator b) noexcept { return a.i_ == b.i_; }

        private:
            const Args* a_{};
            size_t i_{};
        };

        // An AST container's list (a query's GROUP BY, a VALUES row, ...), its items L2 nodes.
        explicit Args(const std::vector<ExprH>& v) noexcept: v_(&v) {}
        // An L2 node's: up to three fixed operands (a null map an absent one), then a
        // sequence's; B2c4d: `holes`, ascending, the places in the sequence of operands it
        // does not hold (a JSON_TABLE column's call's: null ones).
        Args(std::initializer_list<l2::Map> fixed, logos::writ::ArrayRef tail = {}, logos::writ::ArrayRef holes = {}) noexcept
            : tail_(tail), holes_(holes)
        {
            for (l2::Map m: fixed) fixed_[nfixed_++] = m;
        }
        size_t size() const noexcept;
        bool empty() const noexcept { return size() == 0; }
        ExprRef operator[](size_t i) const noexcept;
        ExprRef front() const noexcept { return (*this)[0]; }
        ExprRef back() const noexcept { return (*this)[size() - 1]; }
        iterator begin() const noexcept { return iterator(this, 0); }
        iterator end() const noexcept { return iterator(this, size()); }

    private:
        const std::vector<ExprH>* v_{};
        l2::Map fixed_[3]{};
        uint8_t nfixed_{};
        logos::writ::ArrayRef tail_{};
        logos::writ::ArrayRef holes_{};
    };

    ast::EK kind() const noexcept;
    ast::Pos pos() const noexcept;
    ast::Pos op_pos() const noexcept;
    ast::Lit lit() const noexcept;
    TextRef text() const noexcept;
    TextRef qual() const noexcept;
    TextRef op() const noexcept;
    Args args() const noexcept;
    ExprRef else_() const noexcept;
    QueryRef query() const noexcept;
    ast::TypeName type() const;
    int param() const noexcept;
    bool distinct() const noexcept;
    bool star() const noexcept;
    bool negated() const noexcept;
    bool symmetric() const noexcept;
    // B2c4c2: an assignment's subscript (SET a[i] = v): no base, its operands {lo[, hi]}.
    bool spec() const noexcept;
    bool parens() const noexcept;
    bool sql_syntax() const noexcept;
    WindowRef over() const noexcept;
    ExprRef filter() const noexcept;
    // An AST node's clauses, or those an L2 Json item holds (made: hold the pointer, not a
    // reference into it).
    std::shared_ptr<JsonClause> json() const;
    Sorts agg_order() const noexcept;
    bool within_group() const noexcept;
    std::vector<std::string> arg_names() const;
    std::vector<ast::Pos> arg_name_pos() const;
    int variadic() const noexcept;
    // S6c, B2c4b: a stored expression's root's text as written (an L2 item's key 46).
    std::optional<std::string_view> src() const noexcept;

private:
    uint64_t code() const noexcept { return m_.schema_type_code(); }
    static ExprRef at(l2::Map m, uint8_t k) noexcept { return of_l2(l2::child(m, k)); }
    static ExprRef opt(l2::Map m, uint8_t k) noexcept { return l2::has(m, k) ? at(m, k) : ExprRef(); }

    l2::Map m_{};
};

// M4 B2c1: an expression as the AST's containers hold it (a query's WHERE, a select
// item, a column's DEFAULT, ...): its owner and its ExprRef. `->` and `*` read it as an
// ExprRef; ast() is the node for the makers that change it, until B2c3. B2c2b: or an L2
// node and what keeps its document (`ExprH::l2`); the bridges below make it an AST of its
// ExprRef, once, and hold that from then on (the L2 node's document kept: an ExprRef read
// before still reads).
class ExprH {
public:
    ExprH() = default;
    ExprH(std::nullptr_t) noexcept {}
    // B2c4c2: an expression is an L2 node; a maker finishes it with a writer.
    ExprH(std::shared_ptr<ast::Expr>) = delete("B2c4c2: an expression is an L2 node: finish it with a writer (L2Writer::finish, make_node)");
    static ExprH l2(std::shared_ptr<const void> doc, ExprRef node) noexcept
    {
        assert((!node || node.is_l2()) && "B2c4c2: an ExprH holds an L2 node");
        ExprH h;
        h.doc_ = std::move(doc);
        h.r_ = node;
        return h;
    }
    ExprH& operator=(std::nullptr_t) noexcept
    {
        r_ = ExprRef();
        doc_.reset();
        return *this;
    }

    explicit operator bool() const noexcept { return bool(r_); }
    const ExprRef& operator*() const noexcept { return r_; }
    const ExprRef* operator->() const noexcept { return std::addressof(r_); }
    operator ExprRef() const noexcept { return r_; }
    ExprRef ref() const noexcept { return r_; }
    // Its node's document (none: a node of a document another keeps).
    const std::shared_ptr<const void>& doc() const noexcept { return doc_; }
    // Its operand c (an L2 node's: of its document).
    ExprH operand(ExprRef c) const;

    // S6c (docs/sql-stored-expressions-design.md), B2c4b: a stored expression's text as
    // written. with_src: written into the item in place (its maker's own: the parse's, the
    // stored trees' reader's).
    std::optional<std::string_view> src() const noexcept { return r_.src(); }
    ExprH with_src(std::string_view s) const;

    // B2c4c2: no AST of it (an edit makes a new tree: rewrite, lib/front/front.hpp).
    const std::shared_ptr<ast::Expr>& ast() const = delete("B2c4c2: an ExprH is an L2 node: read it as an ExprRef; an edit makes a new tree (rewrite, lib/front/front.hpp)");
    operator const std::shared_ptr<ast::Expr>&() const = delete("B2c4c2: an ExprH is an L2 node: read it as an ExprRef");
    const ast::Expr* get() const = delete("B2c2b: id() for an ExprH's identity");

private:
    ExprRef r_;
    std::shared_ptr<const void> doc_;
};

// ExprRef::Args' members that need ExprH complete.
inline size_t ExprRef::Args::size() const noexcept { return v_ ? v_->size() : nfixed_ + tail_.size() + holes_.size(); }
inline ExprRef ExprRef::Args::operator[](size_t i) const noexcept
{
    if (v_) return (*v_)[i].ref();
    if (i < nfixed_) return fixed_[i].is_null() ? ExprRef() : of_l2(fixed_[i]);
    size_t k = i - nfixed_;
    if (holes_.size()) [[unlikely]] {
        size_t before = 0;
        for (uint64_t h = 0; h < holes_.size(); h++) {
            const auto at = size_t(logos::idl::Wire<int64_t>::read(holes_.get(h), holes_.holder()));
            if (at == k) return ExprRef();
            if (at < k) before++;
        }
        k -= before;
    }
    return of_l2(l2::Map(tail_.get(k), tail_.holder()));
}

}   // namespace memoria::sql

template <>
struct std::formatter<memoria::sql::TextRef, char>: std::formatter<std::string_view, char> {};


namespace memoria::sql {

// ExprRef's accessors, ast::Expr complete: an ast::Expr's field, or the L2 item's
// (lib/analyze/l3.cpp's Reader makes the same ast::Expr of it: the law of B2c2a,
// sql_l2_test.cpp).
inline ast::EK ExprRef::kind() const noexcept
{
    using EK = ast::EK;
    namespace c = l2::code;
    switch (code()) {
        case c::Lit: return EK::literal;
        case c::Unary: return EK::unary;
        case c::Binary: return EK::binary;
        case c::Func: return EK::func;
        case c::Case: return EK::case_;
        case c::Cast: return EK::cast;
        case c::Is: return EK::is;
        case c::Between: return EK::between;
        case c::InList: return EK::in_list;
        case c::Like: return EK::like;
        case c::Row: return EK::row;
        case c::Array: return EK::array;
        case c::Subscript: return EK::subscript;
        case c::AnyArray: return EK::any_array;
        case c::Field: return EK::field;
        case c::Collate: return EK::collate;
        case c::Json: return l2::has(m_, 1) ? EK::is_json : EK::json_ctor;
        case c::SubLink:
            switch (l2::num<uint8_t>(m_, 1, 0)) {
                case 1: return EK::exists;
                case 2: return EK::subquery;
                case 3: return EK::in_query;
                default: return EK::array;
            }
        case c::ColName: return EK::column;
        case c::ParamRef: return EK::param;
        case c::DefaultExpr: return EK::default_;
        default: return EK::literal;   // L3's own (Var, OutputRef, ...): not L2's
    }
}
inline ast::Pos ExprRef::pos() const noexcept { return l2::num<uint32_t>(m_, l2::Pos, 0); }
inline ast::Pos ExprRef::op_pos() const noexcept
{
    return code() == l2::code::Cast ? l2::num<uint32_t>(m_, l2::OpPos, 0) : 0;
}
inline ast::Lit ExprRef::lit() const noexcept
{
    return code() == l2::code::Lit ? ast::Lit(l2::num<uint8_t>(m_, 1, 0)) : ast::Lit{};
}
inline TextRef ExprRef::text() const noexcept
{
    namespace c = l2::code;
    switch (code()) {
        case c::Lit: case c::Field: case c::Collate: case c::ColName: return l2::str(m_, 2);
        case c::AnyArray: return std::string_view(l2::has(m_, 4) ? "all" : "any");
        case c::SubLink: return l2::str(m_, 4);
        case c::Func: return l2::str(m_, 47);   // B2c4c2: an UPDATE target's call's
        default: return std::string_view();
    }
}
inline TextRef ExprRef::qual() const noexcept
{
    switch (code()) {
        case l2::code::ColName: return l2::str(m_, 1);
        case l2::code::Func: return l2::str(m_, 45);
        default: return std::string_view();
    }
}
inline TextRef ExprRef::op() const noexcept
{
    namespace c = l2::code;
    switch (code()) {
        case c::Unary: case c::Binary: case c::Func: case c::Like: case c::AnyArray: return l2::str(m_, 1);
        case c::Is: return l2::str(m_, 2);
        case c::SubLink: return l2::str(m_, 3);
        default: return std::string_view();
    }
}
inline ExprRef::Args ExprRef::args() const noexcept
{
    namespace c = l2::code;
    using l2::child;
    const l2::Map m = m_;
    auto opt = [&](uint8_t k) { return l2::has(m, k) ? child(m, k) : l2::Map(); };
    switch (code()) {
        case c::Unary: return Args({child(m, 2)});
        case c::Binary: case c::AnyArray: return Args({child(m, 2), child(m, 3)});
        case c::Func: return Args(std::initializer_list<l2::Map>{}, l2::seq(m, 2));
        case c::Case: return Args({opt(1)}, l2::seq(m, 2));
        case c::Cast: case c::Field: case c::Collate: return Args({child(m, 1)});
        case c::Is: return l2::has(m, 3) ? Args({child(m, 1), child(m, 3)}) : Args({child(m, 1)});
        case c::Between: return Args({child(m, 1), child(m, 2), child(m, 3)});
        case c::InList: return Args({child(m, 1)}, l2::seq(m, 2));
        case c::Like: return l2::has(m, 4) ? Args({child(m, 2), child(m, 3), child(m, 4)}) : Args({child(m, 2), child(m, 3)});
        case c::Row: case c::Array: return Args(std::initializer_list<l2::Map>{}, l2::seq(m, 1));
        case c::Subscript:
            if (l2::has(m, 6)) return l2::has(m, 4) ? Args({opt(2), opt(3)}) : Args({opt(2)});   // an assignment's
            if (l2::has(m, 3) || l2::has(m, 4)) return Args({child(m, 1), opt(2), opt(3)});
            return Args({child(m, 1), opt(2)});
        case c::Json: return Args(std::initializer_list<l2::Map>{}, l2::seq(m, 3), l2::seq(m, 21));   // B2c4d: its holes
        case c::SubLink: return l2::has(m, 2) ? Args({child(m, 2)}) : Args(std::initializer_list<l2::Map>{});
        default: return Args(std::initializer_list<l2::Map>{});
    }
}
inline ExprRef ExprRef::else_() const noexcept
{
    return code() == l2::code::Case ? opt(m_, 3) : ExprRef();
}
// A TypeRef item's type name (a cast's, B5a: PREPARE's parameters').
namespace l2 {
inline ast::TypeName type_value(Map t)
{
    ast::TypeName r;
    r.name = std::string(l2::str(t, 1));
    r.m1 = l2::num<int32_t>(t, 2, -1);
    r.m2 = l2::num<int32_t>(t, 3, ast::NoMod);
    r.collation = std::string(l2::str(t, 4));
    r.pos = l2::num<uint32_t>(t, 40, 0);
    r.coll_pos = l2::num<uint32_t>(t, 43, 0);
    return r;
}
}   // namespace l2
inline ast::TypeName ExprRef::type() const
{
    if (code() != l2::code::Cast) return ast::TypeName{};
    return l2::type_value(l2::child(m_, 2));
}
inline int ExprRef::param() const noexcept
{
    return code() == l2::code::ParamRef ? l2::num<int32_t>(m_, 1, 0) : 0;
}
inline bool ExprRef::distinct() const noexcept { return code() == l2::code::Func && l2::has(m_, 3); }
inline bool ExprRef::star() const noexcept
{
    namespace c = l2::code;
    switch (code()) {
        case c::Func: return l2::has(m_, 4);
        case c::ColName: return l2::has(m_, 3);
        case c::Field: return l2::num<uint32_t>(m_, 3, 0) > 0;
        case c::Subscript: return l2::has(m_, 4);
        default: return false;
    }
}
inline bool ExprRef::negated() const noexcept
{
    namespace c = l2::code;
    switch (code()) {
        case c::Is: case c::Between: case c::Json: return l2::has(m_, 4);
        case c::InList: return l2::has(m_, 3);
        case c::Like: case c::SubLink: return l2::has(m_, 5);
        default: return false;
    }
}
inline bool ExprRef::symmetric() const noexcept { return code() == l2::code::Between && l2::has(m_, 5); }
inline bool ExprRef::spec() const noexcept { return code() == l2::code::Subscript && l2::has(m_, 6); }
inline bool ExprRef::parens() const noexcept
{
    switch (code()) {
        case l2::code::Subscript: return l2::has(m_, 5);
        case l2::code::Row: return l2::has(m_, 2) || l2::has(m_, l2::Parens);
        default: return l2::has(m_, l2::Parens);
    }
}
inline bool ExprRef::sql_syntax() const noexcept { return code() == l2::code::Func && l2::has(m_, 11); }
inline ExprRef ExprRef::filter() const noexcept
{
    return code() == l2::code::Func ? opt(m_, 9) : ExprRef();
}
inline bool ExprRef::within_group() const noexcept { return code() == l2::code::Func && l2::has(m_, 12); }
inline std::vector<std::string> ExprRef::arg_names() const
{
    std::vector<std::string> r;
    if (code() != l2::code::Func || !l2::has(m_, 5)) return r;
    const auto ns = l2::seq(m_, 5);
    for (uint64_t i = 0; i < ns.size(); i++) r.emplace_back(l2::str(l2::Map(ns.get(i), ns.holder()), 1));
    return r;
}
inline std::vector<ast::Pos> ExprRef::arg_name_pos() const
{
    std::vector<ast::Pos> r;
    if (code() != l2::code::Func || !l2::has(m_, 5)) return r;
    r.assign(l2::seq(m_, 5).size(), 0);
    const auto ps = l2::seq(m_, 44);
    for (uint64_t i = 0; i < ps.size() && i < r.size(); i++) r[i] = ast::Pos(logos::idl::Wire<int64_t>::read(ps.get(i), ps.holder()));
    return r;
}
inline int ExprRef::variadic() const noexcept
{
    return code() == l2::code::Func ? l2::num<int32_t>(m_, 6, -1) : -1;
}
inline std::optional<std::string_view> ExprRef::src() const noexcept
{
    if (!l2::has(m_, 46)) return std::nullopt;
    return l2::str(m_, 46);
}

// An ast::Expr of what an ExprRef reads (an L2 node's: B2c2b's bridges): the node alone,
// its operands the L2 nodes they are (their identity kept: the binder's record holds
// them by it), `doc` keeping their document.
inline ExprH operand_of(ExprRef a, const std::shared_ptr<const void>& doc)
{
    if (!a) return nullptr;
    if (!a.is_l2()) [[unlikely]] {   // B2c4c2: a writer's input is no operand
        assert(false && "an operand is an L2 node");
        std::terminate();
    }
    return ExprH::l2(doc, a);
}

// A handle of what an ExprRef reads, owning nothing (its owner outlives it).
inline ExprH borrowed(ExprRef a) { return operand_of(a, nullptr); }

inline ExprH ExprH::operand(ExprRef c) const
{
    if (!c) return nullptr;
    return l2(doc_, c);
}


inline ExprH ExprH::with_src(std::string_view s) const
{
    if (!r_) return *this;
    auto m = r_.l2_map().own();
    auto a = logos::idl::Wire<std::optional<std::string_view>>::make(m.holder(), std::optional<std::string_view>(s));
    if (!a || !m.put(46, *a)) std::terminate();   // out of memory (docs/error-model.md)
    return *this;
}

}   // namespace memoria::sql

#include <memoria/sql/defs.hpp>   // (B6e1: after ExprH)

namespace memoria::sql::ast {

// M4 B6e1: defs.hpp's, named here too until B6e4.
using sql::SeqOpt;
using sql::DbOpt;
using sql::ColumnDef;
using sql::PrivSpec;
using sql::RoleOpt;
using sql::CursorDef;
using sql::FetchDef;
using sql::TableLike;
using sql::CheckDef;
using sql::PartKeyDef;
using sql::PartSpecDef;
using sql::PartBoundDef;
using sql::FkDef;
using sql::FnArgDef;
using sql::FnDef;
using sql::TriggerDef;
using sql::PolicyDef;
using sql::FnRef;
using sql::OrderItem;
using sql::FrameBound;
using sql::WindowDef;
using sql::JsonFormat;
using sql::JsonClause;
using sql::JsonTableCol;
using sql::JsonTable;
using sql::RangeKind;

// SQL/JSON's FORMAT JSON [ENCODING e] (J4.1); `json` false: none given.

using SK = sql::SK;   // M4 B6a: memoria/sql/statement.hpp's, until B6e

}   // namespace memoria::sql::ast

// query_ref.hpp: the readings of a query (ExprRef's query(), over(), agg_order() are its),
// QueryH (Stmt::query's).
#include <memoria/sql/query_ref.hpp>

namespace memoria::sql {
// M4 B4d: a statement's L2 item (lib/ir/l3.logos's Insert, Update, Delete, Merge; B4e,
// Copy) and what keeps its document; DmlRef and CopyRef read it (dml_ref.hpp).
struct StmtH {
    l2::Map m;
    std::shared_ptr<const void> doc;
    explicit operator bool() const noexcept { return !m.is_null(); }
};
}   // namespace memoria::sql

namespace memoria::sql::ast {

// M4 B6b: a parsed statement: its kind, text, place, truncated names' notices and its item
// (the families' fields, B6c its query, B6d its statements, read by their readers:
// stmt_ref.hpp, dml_ref.hpp). The parse fills a Draft (below) and seals it into one.
struct Stmt {
    SK kind{};
    Pos pos{};
    std::string text;              // the statement's own text
    // Its names longer than 63 bytes, truncated (PostgreSQL's NAMEDATALEN):
    // their notices' messages, given at each run.
    std::vector<std::string> truncated;
    // Its item (B4d-B5g3): its family's form, the parse's or a maker's, read by its reader.
    StmtH item;
};

using StmtP = std::shared_ptr<Stmt>;


}

// dml_ref.hpp: the reading of a DML statement (M4 B4a); stmt_ref.hpp, of the others (B5).
#include <memoria/sql/dml_ref.hpp>
#include <memoria/sql/stmt_ref.hpp>
