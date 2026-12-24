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

// M4 B3a (docs/sql-binder-writ-design.md): the binder's reading of a query, as B2a's
// ExprRef is of an expression. QueryRef, RangeRef (a FROM item), ItemRef (a select
// list's item), CteRef (a WITH query), SortRef (a sort key), WindowRef (a window):
// ast::Query's, TableRef's, SelectItem's, Cte's, OrderItem's and WindowDef's fields as
// accessors of the same names, borrowing (the statement, or the document, outlives them).
// Lists read as RefList (an element by its Ref), NameRefs (TextRefs) and ExprRef::Args.
// B3c: each holds an AST node or an L2 item (`of_l2`, lib/ir/l3.logos's Query, Item,
// RelName, ...): its accessors read the item's fields. What L2 does not hold before B4 (a
// WITH query's DML, JSON_TABLE) an L2 item reads as none; `ast()` is the AST's alone.
// Included by ast.hpp at its end (ExprRef's query(), over() and agg_order() are these).
#pragma once

#include <memoria/sql/ast.hpp>

namespace memoria::sql {

namespace l2 {
namespace code {
inline constexpr uint64_t Name = 0x3000000000006ull, TypeRef = 0x3000000000009ull, SortKey = 0x300000000001bull,
                          WindowDef = 0x300000000001cull, FrameBound = 0x300000000001dull, Query = 0x3000000000040ull,
                          Cte = 0x3000000000042ull, GroupingSet = 0x3000000000043ull, QueryRange = 0x3000000000047ull,
                          JoinRange = 0x3000000000048ull, FuncRange = 0x3000000000049ull, ColDefName = 0x300000000004aull,
                          Item = 0x300000000004eull, RelName = 0x300000000004full, JsonTableCol = 0x3000000000050ull,
                          JsonTableRange = 0x3000000000051ull;
}
inline Map at(logos::writ::ArrayRef a, uint64_t i) noexcept { return Map(a.get(i), a.holder()); }
inline Map opt_child(Map m, uint8_t k) noexcept { return has(m, k) ? child(m, k) : Map(); }
}   // namespace l2

// How a list's element reads as R from its L2 item.
template <typename R>
struct L2Element {
    static R of(l2::Map m) noexcept { return R::of_l2(m); }
};
template <>
struct L2Element<TextRef> {   // a Name
    static TextRef of(l2::Map m) noexcept { return l2::str(m, 1); }
};
template <>
struct L2Element<ExprRef::Args> {   // a Row
    static ExprRef::Args of(l2::Map m) noexcept { return ExprRef::Args(std::initializer_list<l2::Map>{}, l2::seq(m, 1)); }
};

// A list of a query's parts read as R (each made of its element): a vector's, or an L2
// sequence's.
template <typename V, typename R>
class RefList {
public:
    class iterator {
    public:
        using value_type = R;
        using difference_type = std::ptrdiff_t;
        iterator() = default;
        iterator(const std::vector<V>* v, logos::writ::ArrayRef a, size_t i) noexcept: v_(v), a_(a), i_(i) {}
        R operator*() const noexcept { return v_ ? R((*v_)[i_]) : L2Element<R>::of(l2::at(a_, i_)); }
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
        friend bool operator==(const iterator& a, const iterator& b) noexcept { return a.i_ == b.i_; }

    private:
        const std::vector<V>* v_{};   // the vector's, not the list's: a list is often a temporary
        logos::writ::ArrayRef a_{};
        size_t i_{};
    };

    RefList() = default;
    explicit RefList(const std::vector<V>& v) noexcept: v_(&v) {}
    explicit RefList(logos::writ::ArrayRef a) noexcept: a_(a) {}
    size_t size() const noexcept { return v_ ? v_->size() : size_t(a_.size()); }
    bool empty() const noexcept { return size() == 0; }
    R operator[](size_t i) const noexcept { return v_ ? R((*v_)[i]) : L2Element<R>::of(l2::at(a_, i)); }
    R front() const noexcept { return (*this)[0]; }
    R back() const noexcept { return (*this)[size() - 1]; }
    iterator begin() const noexcept { return iterator(v_, a_, 0); }
    iterator end() const noexcept { return iterator(v_, a_, size()); }
    // As the vector it reads (a copy), for what keeps one.
    std::vector<std::string> strings() const
        requires std::same_as<V, std::string>
    {
        if (v_) return *v_;
        std::vector<std::string> r;
        r.reserve(size());
        for (TextRef t: *this) r.emplace_back(t);
        return r;
    }

private:
    const std::vector<V>* v_{};
    logos::writ::ArrayRef a_{};
};

using NameRefs = RefList<std::string, TextRef>;
using Exprs = ExprRef::Args;

class QueryRef;

class SortRef {
public:
    SortRef(const ast::OrderItem& o) noexcept: o_(&o) {}
    static SortRef of_l2(l2::Map m) noexcept { return SortRef(m); }
    void operator&() const = delete("a SortRef is read, not kept: its identity is its expr()'s");
    ExprRef expr() const noexcept { return o_ ? ExprRef(o_->expr) : ExprRef::of_l2(l2::child(m_, 1)); }
    bool desc() const noexcept { return o_ ? o_->desc : l2::has(m_, 2); }
    int nulls() const noexcept { return o_ ? o_->nulls : l2::num<uint8_t>(m_, 3, 0); }
    const ast::OrderItem& ast() const noexcept { return *o_; }

private:
    explicit SortRef(l2::Map m) noexcept: m_(m) {}
    const ast::OrderItem* o_{};
    l2::Map m_{};
};

// A window: an OVER's, or a WINDOW clause's entry (its name; an OVER's none).
class WindowRef {
public:
    WindowRef() = default;
    WindowRef(const ast::WindowDef& w) noexcept: w_(&w) {}
    WindowRef(const std::shared_ptr<ast::WindowDef>& w) noexcept: w_(w.get()) {}
    WindowRef(const std::pair<std::string, std::shared_ptr<ast::WindowDef>>& w) noexcept: w_(w.second.get()), name_(&w.first) {}
    static WindowRef of_l2(l2::Map m) noexcept
    {
        WindowRef r;
        r.m_ = m;
        return r;
    }

    explicit operator bool() const noexcept { return w_ != nullptr || !m_.is_null(); }
    void operator&() const = delete("a WindowRef is read, not kept");

    // A frame's bound, read.
    struct Bound {
        ast::BoundKind kind{ast::BoundKind::current};
        ExprRef n;
        ast::Pos pos{};
    };

    TextRef name() const noexcept { return w_ ? TextRef(name_ ? std::string_view(*name_) : std::string_view()) : TextRef(l2::str(m_, 1)); }
    Exprs partition() const noexcept;
    Sorts order() const noexcept { return w_ ? Sorts(w_->order) : Sorts(l2::seq(m_, 4)); }
    ast::FrameMode mode() const noexcept { return w_ ? w_->mode : ast::FrameMode(l2::num<uint8_t>(m_, 5, 0)); }
    Bound start() const noexcept { return bound(true); }
    Bound end() const noexcept { return bound(false); }
    char exclude() const noexcept { return w_ ? w_->exclude : char(l2::num<uint8_t>(m_, 8, 0)); }
    bool between() const noexcept { return w_ ? w_->between : l2::has(m_, 9); }
    TextRef ref() const noexcept { return w_ ? TextRef(w_->ref) : TextRef(l2::str(m_, 2)); }
    bool bare() const noexcept { return w_ ? w_->bare : l2::has(m_, 10); }
    ast::Pos pos() const noexcept { return w_ ? w_->pos : l2::num<uint32_t>(m_, l2::Pos, 0); }

    // The window as an ast::WindowDef (the binder's resolution makes new ones of it): an
    // L2 item's expressions the handles they are, `doc` keeping them (none: borrowed, the
    // statement's document outlives it).
    ast::WindowDef def(const std::shared_ptr<const void>& doc = nullptr) const;
    bool is_l2() const noexcept { return !w_ && !m_.is_null(); }
    const ast::WindowDef& ast() const noexcept { return *w_; }

private:
    Bound bound(bool start) const noexcept
    {
        if (w_) {
            const ast::FrameBound& b = start ? w_->start : w_->end;
            return Bound{b.kind, ExprRef(b.n), b.pos};
        }
        const uint8_t k = start ? 6 : 7;
        if (!l2::has(m_, k)) return Bound{start ? ast::BoundKind::unbounded_preceding : ast::BoundKind::current, ExprRef(), 0};
        const l2::Map b = l2::child(m_, k);
        return Bound{ast::BoundKind(l2::num<uint8_t>(b, 1, 0)), l2::has(b, 2) ? ExprRef::of_l2(l2::child(b, 2)) : ExprRef(),
                     l2::num<uint32_t>(b, l2::Pos, 0)};
    }

    const ast::WindowDef* w_{};
    const std::string* name_{};
    l2::Map m_{};
};
using Windows = RefList<std::pair<std::string, std::shared_ptr<ast::WindowDef>>, WindowRef>;

class ItemRef {
public:
    ItemRef(const ast::SelectItem& i) noexcept: i_(&i) {}
    static ItemRef of_l2(l2::Map m) noexcept { return ItemRef(m); }
    void operator&() const = delete("an ItemRef's identity is id(), not its address");
    ExprRef expr() const noexcept { return i_ ? ExprRef(i_->expr) : (l2::has(m_, 1) ? ExprRef::of_l2(l2::child(m_, 1)) : ExprRef()); }
    TextRef alias() const noexcept { return i_ ? TextRef(i_->alias) : TextRef(l2::str(m_, 2)); }
    bool star() const noexcept { return i_ ? i_->star : l2::has(m_, 3); }
    TextRef star_qual() const noexcept { return i_ ? TextRef(i_->star_qual) : TextRef(l2::str(m_, 4)); }
    ast::Pos pos() const noexcept { return i_ ? i_->pos : l2::num<uint32_t>(m_, l2::Pos, 0); }
    // Identity: the binder's record keys a star by it.
    const void* id() const noexcept { return i_ ? static_cast<const void*>(i_) : static_cast<const void*>(m_.ptr()); }
    const ast::SelectItem& ast() const noexcept { return *i_; }

private:
    explicit ItemRef(l2::Map m) noexcept: m_(m) {}
    const ast::SelectItem* i_{};
    l2::Map m_{};
};

class CteRef {
public:
    CteRef(const ast::Cte& c) noexcept: c_(&c) {}
    static CteRef of_l2(l2::Map m) noexcept { return CteRef(m); }
    void operator&() const = delete("a CteRef's identity is id(), not its address");
    TextRef name() const noexcept { return c_ ? TextRef(c_->name) : TextRef(l2::str(m_, 1)); }
    NameRefs cols() const noexcept { return c_ ? NameRefs(c_->cols) : NameRefs(l2::seq(m_, 2)); }
    QueryRef query() const noexcept;
    // G6's: the AST's until B4 (an L2 WITH query has none).
    const std::shared_ptr<ast::Stmt>& dml() const noexcept
    {
        static const std::shared_ptr<ast::Stmt> none;
        return c_ ? c_->dml : none;
    }
    // A data-modifying WITH query: the AST's statement, or L2's mark of a nested one (B2c4c).
    bool modifies() const noexcept { return c_ ? (c_->dml || c_->modifies) : l2::has(m_, 4); }
    ast::Pos pos() const noexcept { return c_ ? c_->pos : l2::num<uint32_t>(m_, l2::Pos, 0); }
    const void* id() const noexcept { return c_ ? static_cast<const void*>(c_) : static_cast<const void*>(m_.ptr()); }
    const ast::Cte& ast() const noexcept { return *c_; }

private:
    explicit CteRef(l2::Map m) noexcept: m_(m) {}
    const ast::Cte* c_{};
    l2::Map m_{};
};

class RangeRef {
public:
    RangeRef() = default;
    RangeRef(const ast::TableRef& t) noexcept: t_(&t) {}
    RangeRef(const ast::TableRefP& t) noexcept: t_(t.get()) {}
    static RangeRef of_l2(l2::Map m) noexcept
    {
        RangeRef r;
        r.m_ = m;
        return r;
    }

    explicit operator bool() const noexcept { return t_ != nullptr || !m_.is_null(); }
    void operator&() const = delete("a RangeRef's identity is id(), not its address");
    const void* id() const noexcept { return t_ ? static_cast<const void*>(t_) : static_cast<const void*>(m_.ptr()); }
    friend bool operator==(RangeRef a, RangeRef b) noexcept { return a.id() == b.id(); }
    bool is_l2() const noexcept { return !t_ && !m_.is_null(); }

    ast::TableRef::K kind() const noexcept
    {
        if (t_) [[likely]] return t_->kind;
        switch (code()) {
            case l2::code::QueryRange: return ast::TableRef::K::subquery;
            case l2::code::JoinRange: return ast::TableRef::K::join;
            case l2::code::FuncRange:
            case l2::code::JsonTableRange: return ast::TableRef::K::function;
            default: return ast::TableRef::K::table;
        }
    }
    ast::Pos pos() const noexcept { return t_ ? t_->pos : l2::num<uint32_t>(m_, l2::Pos, 0); }
    ast::Pos name_end() const noexcept { return t_ ? t_->name_end : l2::num<uint32_t>(m_, 42, 0); }
    TextRef schema() const noexcept
    {
        if (t_) [[likely]] return std::string_view(t_->schema);
        switch (code()) {
            case l2::code::RelName: return l2::str(m_, 1);
            case l2::code::FuncRange: return l2::str(m_, 7);
            default: return std::string_view();
        }
    }
    TextRef name() const noexcept
    {
        if (t_) [[likely]] return std::string_view(t_->name);
        switch (code()) {
            case l2::code::RelName: return l2::str(m_, 2);
            case l2::code::FuncRange: return l2::str(l2::child(m_, 1), 1);
            case l2::code::JsonTableRange: return std::string_view("json_table");
            default: return std::string_view();
        }
    }
    TextRef alias() const noexcept { return t_ ? TextRef(t_->alias) : TextRef(l2::str(m_, alias_key())); }
    NameRefs col_aliases() const noexcept { return t_ ? NameRefs(t_->col_aliases) : NameRefs(l2::seq(m_, alias_key() + 1)); }
    QueryRef query() const noexcept;
    ast::JoinKind join() const noexcept { return t_ ? t_->join : ast::JoinKind(code() == l2::code::JoinRange ? l2::num<uint8_t>(m_, 1, 0) : 0); }
    RangeRef left() const noexcept { return t_ ? RangeRef(t_->left) : join_side(2); }
    RangeRef right() const noexcept { return t_ ? RangeRef(t_->right) : join_side(3); }
    ExprRef on() const noexcept
    {
        if (t_) [[likely]] return t_->on;
        return code() == l2::code::JoinRange && l2::has(m_, 4) ? ExprRef::of_l2(l2::child(m_, 4)) : ExprRef();
    }
    NameRefs using_cols() const noexcept
    {
        if (t_) [[likely]] return NameRefs(t_->using_cols);
        return code() == l2::code::JoinRange ? NameRefs(l2::seq(m_, 5)) : NameRefs();
    }
    bool natural() const noexcept { return t_ ? t_->natural : code() == l2::code::JoinRange && l2::has(m_, 6); }
    bool lateral() const noexcept
    {
        if (t_) [[likely]] return t_->lateral;
        switch (code()) {
            case l2::code::QueryRange: return l2::has(m_, 4);
            case l2::code::FuncRange: return l2::has(m_, 8);
            default: return false;
        }
    }
    ExprRef::Args args() const noexcept
    {
        if (t_) [[likely]] return ExprRef::Args(t_->args);
        return ExprRef::Args(std::initializer_list<l2::Map>{}, code() == l2::code::FuncRange ? l2::seq(l2::child(m_, 1), 2) : logos::writ::ArrayRef());
    }
    NameRefs arg_names() const noexcept
    {
        if (t_) [[likely]] return NameRefs(t_->arg_names);
        return code() == l2::code::FuncRange ? NameRefs(l2::seq(l2::child(m_, 1), 5)) : NameRefs();
    }
    std::vector<ast::Pos> arg_name_pos() const;
    int variadic() const noexcept
    {
        if (t_) [[likely]] return t_->variadic;
        return code() == l2::code::FuncRange ? l2::num<int32_t>(l2::child(m_, 1), 6, -1) : -1;
    }
    bool ordinality() const noexcept { return t_ ? t_->ordinality : code() == l2::code::FuncRange && l2::has(m_, 6); }
    bool only() const noexcept { return t_ ? t_->only : code() == l2::code::RelName && l2::has(m_, 5); }
    // JSON_TABLE's (J4.3): an AST range's, or one made of an L2 JsonTableRange (B3d4; its
    // expressions the items they are, `doc` keeping their document; a column's function an
    // AST node, its holes put back). Hold the pointer.
    bool has_jtable() const noexcept { return t_ ? bool(t_->jtable) : code() == l2::code::JsonTableRange; }
    std::shared_ptr<ast::JsonTable> jtable(const std::shared_ptr<const void>& doc = nullptr) const;
    std::vector<ast::TableRef::ColDef> col_defs() const;
    bool has_col_defs() const noexcept { return t_ ? t_->has_col_defs : code() == l2::code::FuncRange && l2::has(m_, 5); }
    ast::Pos col_defs_pos() const noexcept { return t_ ? t_->col_defs_pos : (code() == l2::code::FuncRange ? l2::num<uint32_t>(m_, 43, 0) : 0); }

    // B3a–B3d's way to what has not moved (an AST range's alone).
    const ast::TableRef& ast() const noexcept { return *t_; }

private:
    uint64_t code() const noexcept { return m_.schema_type_code(); }
    // An L2 range's alias key; its column aliases' is the next.
    uint8_t alias_key() const noexcept
    {
        switch (code()) {
            case l2::code::RelName: return 3;
            case l2::code::JoinRange: return 7;
            case l2::code::JsonTableRange: return 10;
            default: return 2;   // QueryRange, FuncRange
        }
    }
    RangeRef join_side(uint8_t k) const noexcept { return code() == l2::code::JoinRange ? of_l2(l2::child(m_, k)) : RangeRef(); }

    const ast::TableRef* t_{};
    l2::Map m_{};
};
using Ranges = RefList<ast::TableRefP, RangeRef>;
using ExprRows = RefList<std::vector<ExprH>, ExprRef::Args>;

class QueryRef {
public:
    QueryRef() = default;
    QueryRef(const ast::Query& q) noexcept: q_(&q) {}   // implicit: what has not moved passes an ast::Query
    QueryRef(const ast::QueryP& q) noexcept: q_(q.get()) {}
    static QueryRef of_l2(l2::Map m) noexcept
    {
        QueryRef r;
        r.m_ = m;
        return r;
    }

    explicit operator bool() const noexcept { return q_ != nullptr || !m_.is_null(); }
    void operator&() const = delete("a QueryRef's identity is id(), not its address");
    // Identity: the binder's record keys a query's outputs by it.
    const void* id() const noexcept { return q_ ? static_cast<const void*>(q_) : static_cast<const void*>(m_.ptr()); }
    friend bool operator==(QueryRef a, QueryRef b) noexcept { return a.id() == b.id(); }
    bool is_l2() const noexcept { return !q_ && !m_.is_null(); }
    l2::Map l2_map() const noexcept { return m_; }

    ast::SetOp op() const noexcept { return q_ ? q_->op : ast::SetOp(l2::num<uint8_t>(m_, 3, 0)); }
    bool all() const noexcept { return q_ ? q_->all : l2::has(m_, 4); }
    QueryRef left() const noexcept { return q_ ? QueryRef(q_->left) : opt(5); }
    QueryRef right() const noexcept { return q_ ? QueryRef(q_->right) : opt(6); }
    bool is_values() const noexcept { return q_ ? q_->is_values : l2::has(m_, 7); }
    ExprRows values() const noexcept { return q_ ? ExprRows(q_->values) : ExprRows(l2::seq(m_, 7)); }
    bool distinct() const noexcept { return q_ ? q_->distinct : l2::has(m_, 8); }
    Exprs distinct_on() const noexcept { return q_ ? Exprs(q_->distinct_on) : Exprs(std::initializer_list<l2::Map>{}, l2::seq(m_, 9)); }
    RefList<ast::SelectItem, ItemRef> items() const noexcept
    {
        return q_ ? RefList<ast::SelectItem, ItemRef>(q_->items) : RefList<ast::SelectItem, ItemRef>(l2::seq(m_, 22));
    }
    Ranges from() const noexcept { return q_ ? Ranges(q_->from) : Ranges(l2::seq(m_, 11)); }
    ExprRef where() const noexcept { return q_ ? ExprRef(q_->where) : expr(12); }
    Exprs group() const noexcept { return q_ ? Exprs(q_->group) : Exprs(std::initializer_list<l2::Map>{}, l2::seq(m_, 13)); }
    // GROUP BY's sets of its expressions' indexes (empty: a plain GROUP BY).
    std::vector<std::vector<int>> grouping_sets() const;
    bool has_grouping_sets() const noexcept { return q_ ? !q_->grouping_sets.empty() : l2::has(m_, 14); }
    ExprRef having() const noexcept { return q_ ? ExprRef(q_->having) : expr(15); }
    Windows windows() const noexcept { return q_ ? Windows(q_->windows) : Windows(l2::seq(m_, 16)); }
    Sorts order() const noexcept { return q_ ? Sorts(q_->order) : Sorts(l2::seq(m_, 17)); }
    ExprRef limit() const noexcept { return q_ ? ExprRef(q_->limit) : expr(18); }
    ExprRef offset() const noexcept { return q_ ? ExprRef(q_->offset) : expr(19); }
    bool with_ties() const noexcept { return q_ ? q_->with_ties : l2::has(m_, 20); }
    RefList<ast::Cte, CteRef> with() const noexcept { return q_ ? RefList<ast::Cte, CteRef>(q_->with) : RefList<ast::Cte, CteRef>(l2::seq(m_, 1)); }
    bool recursive() const noexcept { return q_ ? q_->recursive : l2::has(m_, 2); }
    bool locking() const noexcept { return q_ ? q_->locking : l2::has(m_, 21); }
    ast::Pos pos() const noexcept { return q_ ? q_->pos : l2::num<uint32_t>(m_, l2::Pos, 0); }

    // B3a–B3d's way to what has not moved (a query kept, copied or rewritten): an AST
    // query's alone.
    const ast::Query& ast() const noexcept { return *q_; }

private:
    QueryRef opt(uint8_t k) const noexcept { return l2::has(m_, k) ? of_l2(l2::child(m_, k)) : QueryRef(); }
    ExprRef expr(uint8_t k) const noexcept { return l2::has(m_, k) ? ExprRef::of_l2(l2::child(m_, k)) : ExprRef(); }

    const ast::Query* q_{};
    l2::Map m_{};
};

inline QueryRef CteRef::query() const noexcept { return c_ ? QueryRef(c_->query) : QueryRef::of_l2(l2::child(m_, 3)); }
inline QueryRef RangeRef::query() const noexcept
{
    if (t_) [[likely]] return t_->query;
    return code() == l2::code::QueryRange ? QueryRef::of_l2(l2::child(m_, 1)) : QueryRef();
}

inline std::vector<ast::Pos> RangeRef::arg_name_pos() const
{
    if (t_) [[likely]] return t_->arg_name_pos;
    std::vector<ast::Pos> r;
    if (code() != l2::code::FuncRange) return r;
    const l2::Map f = l2::child(m_, 1);
    if (!l2::has(f, 5)) return r;
    r.assign(l2::seq(f, 5).size(), 0);
    const auto ps = l2::seq(f, 44);
    for (uint64_t i = 0; i < ps.size() && i < r.size(); i++) r[i] = ast::Pos(logos::idl::Wire<int64_t>::read(ps.get(i), ps.holder()));
    return r;
}

// An L2 TypeRef's ast::TypeName (its name as written).
inline ast::TypeName type_name_of_l2(l2::Map t)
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

inline std::vector<ast::TableRef::ColDef> RangeRef::col_defs() const
{
    if (t_) [[likely]] return t_->col_defs;
    std::vector<ast::TableRef::ColDef> r;
    if (code() != l2::code::FuncRange) return r;
    const auto ds = l2::seq(m_, 5);
    for (uint64_t i = 0; i < ds.size(); i++) {
        const l2::Map d = l2::at(ds, i);
        r.push_back(ast::TableRef::ColDef{std::string(l2::str(d, 1)), type_name_of_l2(l2::child(d, 2))});
    }
    return r;
}

inline std::vector<std::vector<int>> QueryRef::grouping_sets() const
{
    if (q_) [[likely]] return q_->grouping_sets;
    std::vector<std::vector<int>> r;
    const auto gs = l2::seq(m_, 14);
    for (uint64_t i = 0; i < gs.size(); i++) {
        const auto is = l2::seq(l2::at(gs, i), 1);
        std::vector<int> set;
        for (uint64_t j = 0; j < is.size(); j++) set.push_back(l2::num<int32_t>(l2::at(is, j), 1, 0));
        r.push_back(std::move(set));
    }
    return r;
}

inline Exprs WindowRef::partition() const noexcept
{
    return w_ ? Exprs(w_->partition) : Exprs(std::initializer_list<l2::Map>{}, l2::seq(m_, 3));
}

inline ast::WindowDef WindowRef::def(const std::shared_ptr<const void>& doc) const
{
    if (w_) [[likely]] return *w_;
    ast::WindowDef d;
    for (ExprRef x: partition()) d.partition.push_back(operand_of(x, doc));
    for (const SortRef o: order()) d.order.push_back(ast::OrderItem{operand_of(o.expr(), doc), o.desc(), o.nulls()});
    d.mode = mode();
    const Bound s = start(), e = end();
    d.start = ast::FrameBound{s.kind, operand_of(s.n, doc), s.pos};
    d.end = ast::FrameBound{e.kind, operand_of(e.n, doc), e.pos};
    d.exclude = exclude();
    d.between = between();
    d.ref = std::string(ref());
    d.bare = bare();
    d.pos = pos();
    return d;
}

// ---- M4 B3d1: the AST of what a QueryRef reads (an L2 item's: for the makers, the
// bridges), as node_value is of an expression: its parts made AST, its expressions the
// handles they are (an L2 node's ExprH::l2 over `doc`; none: borrowed, another keeps the
// document). An AST query's is itself, owning nothing.
inline ast::QueryP query_ast(QueryRef q, const std::shared_ptr<const void>& doc = nullptr);

inline std::vector<ExprH> exprs_ast(Exprs xs, const std::shared_ptr<const void>& doc)
{
    std::vector<ExprH> r;
    r.reserve(xs.size());
    for (ExprRef x: xs) r.push_back(operand_of(x, doc));
    return r;
}

inline std::vector<ast::OrderItem> sorts_ast(Sorts xs, const std::shared_ptr<const void>& doc)
{
    std::vector<ast::OrderItem> r;
    r.reserve(xs.size());
    for (const SortRef o: xs) r.push_back(ast::OrderItem{operand_of(o.expr(), doc), o.desc(), o.nulls()});
    return r;
}

inline ast::TableRefP range_ast(RangeRef t, const std::shared_ptr<const void>& doc)
{
    if (!t) return nullptr;
    if (!t.is_l2()) return ast::TableRefP(ast::TableRefP{}, const_cast<ast::TableRef*>(&t.ast()));   // aliasing, owning nothing
    auto r = std::make_shared<ast::TableRef>();
    r->kind = t.kind();
    r->pos = t.pos();
    r->name_end = t.name_end();
    r->schema = t.schema();
    r->name = t.name();
    r->alias = t.alias();
    r->col_aliases = t.col_aliases().strings();
    if (t.query()) r->query = query_ast(t.query(), doc);
    r->join = t.join();
    r->left = range_ast(t.left(), doc);
    r->right = range_ast(t.right(), doc);
    r->on = operand_of(t.on(), doc);
    r->using_cols = t.using_cols().strings();
    r->natural = t.natural();
    r->lateral = t.lateral();
    r->args = exprs_ast(t.args(), doc);
    r->arg_names = t.arg_names().strings();
    r->arg_name_pos = t.arg_name_pos();
    r->variadic = t.variadic();
    r->ordinality = t.ordinality();
    r->only = t.only();
    r->jtable = t.jtable(doc);
    r->col_defs = t.col_defs();
    r->has_col_defs = t.has_col_defs();
    r->col_defs_pos = t.col_defs_pos();
    return r;
}

inline ast::QueryP query_ast(QueryRef q, const std::shared_ptr<const void>& doc)
{
    if (!q) return nullptr;
    if (!q.is_l2()) return ast::QueryP(ast::QueryP{}, const_cast<ast::Query*>(&q.ast()));   // aliasing, owning nothing
    auto r = std::make_shared<ast::Query>();
    r->op = q.op();
    r->all = q.all();
    r->left = query_ast(q.left(), doc);
    r->right = query_ast(q.right(), doc);
    r->is_values = q.is_values();
    for (const Exprs row: q.values()) r->values.push_back(exprs_ast(row, doc));
    r->distinct = q.distinct();
    r->distinct_on = exprs_ast(q.distinct_on(), doc);
    for (const ItemRef it: q.items()) r->items.push_back(ast::SelectItem{operand_of(it.expr(), doc), it.alias(), it.star(), it.star_qual(), it.pos()});
    for (const RangeRef t: q.from()) r->from.push_back(range_ast(t, doc));
    r->where = operand_of(q.where(), doc);
    r->group = exprs_ast(q.group(), doc);
    r->grouping_sets = q.grouping_sets();
    r->having = operand_of(q.having(), doc);
    for (const WindowRef w: q.windows()) r->windows.emplace_back(std::string(w.name()), std::make_shared<ast::WindowDef>(w.def(doc)));
    r->order = sorts_ast(q.order(), doc);
    r->limit = operand_of(q.limit(), doc);
    r->offset = operand_of(q.offset(), doc);
    r->with_ties = q.with_ties();
    for (const CteRef c: q.with()) r->with.push_back(ast::Cte{std::string(c.name()), c.cols().strings(), query_ast(c.query(), doc), c.dml(), c.pos(), c.modifies()});
    r->recursive = q.recursive();
    r->locking = q.locking();
    r->pos = q.pos();
    return r;
}

// An L2 JsonFormat's, JsonBehavior's reading.
inline ast::JsonFormat json_format_of_l2(l2::Map f)
{
    ast::JsonFormat r;
    if (f.is_null()) return r;
    r.json = l2::has(f, 1);
    r.encoding = std::string(l2::str(f, 2));
    r.pos = l2::num<uint32_t>(f, l2::Pos, 0);
    r.enc_pos = l2::num<uint32_t>(f, 43, 0);
    return r;
}
inline ast::JsonClause::Behavior json_behavior_of_l2(l2::Map b)
{
    ast::JsonClause::Behavior r;
    if (b.is_null()) return r;
    r.kind = std::string(l2::str(b, 1));
    r.def = l2::num<int32_t>(b, 2, -1);
    r.pos = l2::num<uint32_t>(b, l2::Pos, 0);
    return r;
}

inline std::shared_ptr<ast::JsonClause> ExprRef::json() const
{
    if (e_) [[likely]] return e_->json;
    if (code() != l2::code::Json) return nullptr;
    // As l3.cpp's Reader makes it (B1's law holds the two alike).
    auto j = std::make_shared<ast::JsonClause>();
    j->form = std::string(l2::str(m_, 2));
    if (l2::has(m_, 5)) {
        const auto fs = l2::seq(m_, 5);
        for (uint64_t i = 0; i < fs.size(); i++) j->formats.push_back(json_format_of_l2(l2::at(fs, i)));
    }
    else {
        j->formats.assign(l2::seq(m_, 3).size() + l2::seq(m_, 21).size(), ast::JsonFormat{});   // B3d4: the holes' too
    }
    j->format = json_format_of_l2(l2::opt_child(m_, 6));
    j->absent = int8_t(l2::num<int32_t>(m_, 7, -1));
    j->unique = int8_t(l2::num<int32_t>(m_, 8, -1));
    if (l2::has(m_, 9)) {
        j->returning = true;
        j->ret = type_name_of_l2(l2::child(m_, 9));
    }
    j->ret_pos = l2::num<uint32_t>(m_, 43, 0);
    j->ret_format = json_format_of_l2(l2::opt_child(m_, 10));
    if (l2::has(m_, 11)) {
        const auto ns = l2::seq(m_, 11);
        for (uint64_t i = 0; i < ns.size(); i++) j->names.emplace_back(l2::str(l2::at(ns, i), 1));
    }
    j->wrapper = int8_t(l2::num<int32_t>(m_, 12, -1));
    j->quotes = int8_t(l2::num<int32_t>(m_, 13, -1));
    j->on_empty = json_behavior_of_l2(l2::opt_child(m_, 14));
    j->on_error = json_behavior_of_l2(l2::opt_child(m_, 15));
    j->column = std::string(l2::str(m_, 16));
    return j;
}

// ExprRef's parts that are these (ast.hpp declares them).
inline QueryRef ExprRef::query() const noexcept
{
    if (e_) [[likely]] return e_->query;
    switch (code()) {
        case l2::code::SubLink: return QueryRef::of_l2(l2::child(m_, 6));
        case l2::code::Json: return l2::has(m_, 17) ? QueryRef::of_l2(l2::child(m_, 17)) : QueryRef();
        default: return QueryRef();
    }
}
inline WindowRef ExprRef::over() const noexcept
{
    if (e_) [[likely]] return e_->over ? WindowRef(*e_->over) : WindowRef();
    switch (code()) {
        case l2::code::Func: return l2::has(m_, 8) ? WindowRef::of_l2(l2::child(m_, 8)) : WindowRef();
        case l2::code::Json: return l2::has(m_, 20) ? WindowRef::of_l2(l2::child(m_, 20)) : WindowRef();
        default: return WindowRef();
    }
}
inline Sorts ExprRef::agg_order() const noexcept
{
    if (e_) [[likely]] return Sorts(e_->agg_order);
    switch (code()) {
        case l2::code::Func: return Sorts(l2::seq(m_, 10));
        case l2::code::Json: return Sorts(l2::seq(m_, 18));
        default: return Sorts();
    }
}

// node_value (ast.hpp declares it): an L2 node's query, OVER and ORDER BY made AST too.
inline ast::Expr node_value(ExprRef r, const std::shared_ptr<const void>& doc)
{
    if (!r.is_l2()) return r.ast();
    ast::Expr e = node_value_plain(r, doc);
    if (const QueryRef q = r.query()) e.query = query_ast(q, doc);
    if (const WindowRef w = r.over()) e.over = std::make_shared<ast::WindowDef>(w.def(doc));
    e.agg_order = sorts_ast(r.agg_order(), doc);
    e.json = r.json();
    return e;
}

// ---- M4 B3d2: a statement's query (Stmt::query), as ExprH is an expression: an AST (a
// maker's) or an L2 query with what keeps its document. Read as a QueryRef (`*`, `->`);
// `ast()` the bridge for the makers (an L2 query's AST made once, by query_ast, and held
// beside it: never one another thread reads).
class QueryH {
public:
    QueryH() = default;
    QueryH(std::nullptr_t) noexcept {}
    QueryH(ast::QueryP q) noexcept: p_(std::move(q)), r_(p_) {}   // implicit: a maker's query
    static QueryH l2(std::shared_ptr<const void> doc, QueryRef q) noexcept
    {
        QueryH h;
        h.doc_ = std::move(doc);
        h.r_ = q;
        return h;
    }
    QueryH& operator=(ast::QueryP q) noexcept
    {
        p_ = std::move(q);
        r_ = QueryRef(p_);
        doc_.reset();
        return *this;
    }
    QueryH& operator=(std::nullptr_t) noexcept
    {
        p_.reset();
        r_ = QueryRef();
        doc_.reset();
        return *this;
    }

    explicit operator bool() const noexcept { return bool(r_); }
    const QueryRef& operator*() const noexcept { return r_; }
    const QueryRef* operator->() const noexcept { return std::addressof(r_); }
    operator QueryRef() const noexcept { return r_; }
    QueryRef ref() const noexcept { return r_; }
    // An L2 query's document (none: an AST's).
    const std::shared_ptr<const void>& doc() const noexcept { return doc_; }

    // The query's reading stays the L2 one (its nodes' identities, what a binder's record
    // keys): the AST made is a copy beside it, its expressions the same handles.
    const ast::QueryP& ast() const
    {
        if (!p_ && r_.is_l2()) [[unlikely]] p_ = query_ast(r_, doc_);
        return p_;
    }
    operator const ast::QueryP&() const = delete("B3d2: read a statement's query as a QueryRef (*, ->); ast() only for a maker");
    const ast::Query* get() const = delete("B3d2: a QueryH is an L2 query or an AST: ->id() for its identity, ast() for an AST");

private:
    mutable ast::QueryP p_;
    QueryRef r_;
    std::shared_ptr<const void> doc_;
};

// ---- M4 B3d4: JSON_TABLE of an L2 range.

inline std::vector<ast::JsonTableCol> json_table_cols_of_l2(logos::writ::ArrayRef cs, const std::shared_ptr<const void>& doc)
{
    std::vector<ast::JsonTableCol> r;
    for (uint64_t i = 0; i < cs.size(); i++) {
        const l2::Map c = l2::at(cs, i);
        ast::JsonTableCol col;
        col.kind = ast::JsonTableCol::K(l2::num<uint8_t>(c, 1, 0));
        col.name = std::string(l2::str(c, 2));
        col.pos = l2::num<uint32_t>(c, l2::Pos, 0);
        if (l2::has(c, 3)) {
            const l2::Map f = l2::child(c, 3);
            ast::Expr x = node_value(ExprRef::of_l2(f), doc);
            const auto hs = l2::seq(f, 21);
            for (uint64_t h = 0; h < hs.size(); h++) {
                const auto at = size_t(logos::idl::Wire<int64_t>::read(hs.get(h), hs.holder()));
                x.args.insert(x.args.begin() + std::ptrdiff_t(std::min(at, x.args.size())), ExprH());
            }
            col.fn = std::make_shared<ast::Expr>(std::move(x));
        }
        col.path = std::string(l2::str(c, 4));
        col.path_pos = l2::num<uint32_t>(c, 43, 0);
        if (l2::has(c, 5)) col.cols = json_table_cols_of_l2(l2::seq(c, 5), doc);
        r.push_back(std::move(col));
    }
    return r;
}

inline std::shared_ptr<ast::JsonTable> RangeRef::jtable(const std::shared_ptr<const void>& doc) const
{
    if (t_) [[likely]] return t_->jtable;
    if (code() != l2::code::JsonTableRange) return nullptr;
    auto jt = std::make_shared<ast::JsonTable>();
    jt->context = operand_of(ExprRef::of_l2(l2::child(m_, 1)), doc);
    jt->format = json_format_of_l2(l2::opt_child(m_, 2));
    jt->path = operand_of(ExprRef::of_l2(l2::child(m_, 3)), doc);
    jt->path_name = std::string(l2::str(m_, 4));
    jt->name_pos = l2::num<uint32_t>(m_, 43, 0);
    jt->names = NameRefs(l2::seq(m_, 5)).strings();
    const auto ps = l2::seq(m_, 6);
    for (uint64_t i = 0; i < ps.size(); i++) jt->passing.push_back(operand_of(ExprRef::of_l2(l2::at(ps, i)), doc));
    const auto fs = l2::seq(m_, 7);
    for (uint64_t i = 0; i < fs.size(); i++) jt->formats.push_back(json_format_of_l2(l2::at(fs, i)));
    jt->on_error = json_behavior_of_l2(l2::opt_child(m_, 8));
    jt->cols = json_table_cols_of_l2(l2::seq(m_, 9), doc);
    return jt;
}

}   // namespace memoria::sql
