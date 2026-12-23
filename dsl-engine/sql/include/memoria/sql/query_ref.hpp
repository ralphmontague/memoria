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
// list's item), CteRef (a WITH query), SortRef (a sort key): ast::Query's, TableRef's,
// SelectItem's, Cte's and OrderItem's fields as accessors of the same names, borrowing
// (the statement, or the document, outlives them). Lists read as RefList (an element by
// its Ref), NameRefs (TextRefs) and ExprRef::Args. They hold an AST node now; B3c gives
// them an L2 item's reading too. What L2 will not hold before B4 (a WITH query's DML, a
// JSON_TABLE, a column definition list's types) stays the AST's.
#pragma once

#include <memoria/sql/ast.hpp>

namespace memoria::sql {

// A list of a query's parts read as R (each made of its element).
template <typename V, typename R>
class RefList {
public:
    class iterator {
    public:
        using value_type = R;
        using difference_type = std::ptrdiff_t;
        iterator() = default;
        iterator(const std::vector<V>* v, size_t i) noexcept: v_(v), i_(i) {}
        R operator*() const noexcept { return R((*v_)[i_]); }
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
        const std::vector<V>* v_{};   // the vector's, not the list's: a list is often a temporary
        size_t i_{};
    };

    RefList() = default;
    explicit RefList(const std::vector<V>& v) noexcept: v_(&v) {}
    size_t size() const noexcept { return v_ ? v_->size() : 0; }
    bool empty() const noexcept { return size() == 0; }
    R operator[](size_t i) const noexcept { return R((*v_)[i]); }
    R front() const noexcept { return (*this)[0]; }
    R back() const noexcept { return (*this)[size() - 1]; }
    iterator begin() const noexcept { return iterator(v_, 0); }
    iterator end() const noexcept { return iterator(v_, size()); }
    // As the vector it reads (a copy), for what keeps one.
    std::vector<std::string> strings() const
        requires std::same_as<V, std::string>
    {
        return v_ ? *v_ : std::vector<std::string>{};
    }

private:
    const std::vector<V>* v_{};
};

using NameRefs = RefList<std::string, TextRef>;

class QueryRef;

class SortRef {
public:
    SortRef(const ast::OrderItem& o) noexcept: o_(&o) {}
    void operator&() const = delete("a SortRef is read, not kept: its identity is its expr()'s");
    ExprRef expr() const noexcept { return o_->expr; }
    bool desc() const noexcept { return o_->desc; }
    int nulls() const noexcept { return o_->nulls; }
    const ast::OrderItem& ast() const noexcept { return *o_; }

private:
    const ast::OrderItem* o_;
};
using Sorts = RefList<ast::OrderItem, SortRef>;

class ItemRef {
public:
    ItemRef(const ast::SelectItem& i) noexcept: i_(&i) {}
    void operator&() const = delete("an ItemRef's identity is id(), not its address");
    ExprRef expr() const noexcept { return i_->expr; }
    TextRef alias() const noexcept { return std::string_view(i_->alias); }
    bool star() const noexcept { return i_->star; }
    TextRef star_qual() const noexcept { return std::string_view(i_->star_qual); }
    ast::Pos pos() const noexcept { return i_->pos; }
    // Identity: the binder's record keys a star by it.
    const void* id() const noexcept { return i_; }
    const ast::SelectItem& ast() const noexcept { return *i_; }

private:
    const ast::SelectItem* i_;
};

class CteRef {
public:
    CteRef(const ast::Cte& c) noexcept: c_(&c) {}
    void operator&() const = delete("a CteRef's identity is id(), not its address");
    TextRef name() const noexcept { return std::string_view(c_->name); }
    NameRefs cols() const noexcept { return NameRefs(c_->cols); }
    QueryRef query() const noexcept;
    const std::shared_ptr<ast::Stmt>& dml() const noexcept { return c_->dml; }   // G6's: the AST's until B4
    ast::Pos pos() const noexcept { return c_->pos; }
    const void* id() const noexcept { return c_; }
    const ast::Cte& ast() const noexcept { return *c_; }

private:
    const ast::Cte* c_;
};

class RangeRef {
public:
    RangeRef() = default;
    RangeRef(const ast::TableRef& t) noexcept: t_(&t) {}
    RangeRef(const ast::TableRefP& t) noexcept: t_(t.get()) {}

    explicit operator bool() const noexcept { return t_ != nullptr; }
    void operator&() const = delete("a RangeRef's identity is id(), not its address");
    const void* id() const noexcept { return t_; }
    friend bool operator==(RangeRef a, RangeRef b) noexcept { return a.id() == b.id(); }

    ast::TableRef::K kind() const noexcept { return t_->kind; }
    ast::Pos pos() const noexcept { return t_->pos; }
    ast::Pos name_end() const noexcept { return t_->name_end; }
    TextRef schema() const noexcept { return std::string_view(t_->schema); }
    TextRef name() const noexcept { return std::string_view(t_->name); }
    TextRef alias() const noexcept { return std::string_view(t_->alias); }
    NameRefs col_aliases() const noexcept { return NameRefs(t_->col_aliases); }
    QueryRef query() const noexcept;
    ast::JoinKind join() const noexcept { return t_->join; }
    RangeRef left() const noexcept { return t_->left; }
    RangeRef right() const noexcept { return t_->right; }
    ExprRef on() const noexcept { return t_->on; }
    NameRefs using_cols() const noexcept { return NameRefs(t_->using_cols); }
    bool natural() const noexcept { return t_->natural; }
    bool lateral() const noexcept { return t_->lateral; }
    ExprRef::Args args() const noexcept { return ExprRef::Args(t_->args); }
    const std::vector<std::string>& arg_names() const noexcept { return t_->arg_names; }
    const std::vector<ast::Pos>& arg_name_pos() const noexcept { return t_->arg_name_pos; }
    int variadic() const noexcept { return t_->variadic; }
    bool ordinality() const noexcept { return t_->ordinality; }
    bool only() const noexcept { return t_->only; }
    const std::shared_ptr<ast::JsonTable>& jtable() const noexcept { return t_->jtable; }   // the AST's (J4.3)
    const std::vector<ast::TableRef::ColDef>& col_defs() const noexcept { return t_->col_defs; }
    bool has_col_defs() const noexcept { return t_->has_col_defs; }
    ast::Pos col_defs_pos() const noexcept { return t_->col_defs_pos; }

    // B3a–B3d's way to what has not moved.
    const ast::TableRef& ast() const noexcept { return *t_; }

private:
    const ast::TableRef* t_{};
};
using Ranges = RefList<ast::TableRefP, RangeRef>;
using Exprs = ExprRef::Args;
using ExprRows = RefList<std::vector<ExprH>, ExprRef::Args>;

class QueryRef {
public:
    QueryRef() = default;
    QueryRef(const ast::Query& q) noexcept: q_(&q) {}   // implicit: what has not moved passes an ast::Query
    QueryRef(const ast::QueryP& q) noexcept: q_(q.get()) {}

    explicit operator bool() const noexcept { return q_ != nullptr; }
    void operator&() const = delete("a QueryRef's identity is id(), not its address");
    // Identity: the binder's record keys a query's outputs by it.
    const void* id() const noexcept { return q_; }
    friend bool operator==(QueryRef a, QueryRef b) noexcept { return a.id() == b.id(); }

    ast::SetOp op() const noexcept { return q_->op; }
    bool all() const noexcept { return q_->all; }
    QueryRef left() const noexcept { return q_->left; }
    QueryRef right() const noexcept { return q_->right; }
    bool is_values() const noexcept { return q_->is_values; }
    ExprRows values() const noexcept { return ExprRows(q_->values); }
    bool distinct() const noexcept { return q_->distinct; }
    Exprs distinct_on() const noexcept { return Exprs(q_->distinct_on); }
    RefList<ast::SelectItem, ItemRef> items() const noexcept { return RefList<ast::SelectItem, ItemRef>(q_->items); }
    Ranges from() const noexcept { return Ranges(q_->from); }
    ExprRef where() const noexcept { return q_->where; }
    Exprs group() const noexcept { return Exprs(q_->group); }
    const std::vector<std::vector<int>>& grouping_sets() const noexcept { return q_->grouping_sets; }
    ExprRef having() const noexcept { return q_->having; }
    const std::vector<std::pair<std::string, std::shared_ptr<ast::WindowDef>>>& windows() const noexcept { return q_->windows; }
    Sorts order() const noexcept { return Sorts(q_->order); }
    ExprRef limit() const noexcept { return q_->limit; }
    ExprRef offset() const noexcept { return q_->offset; }
    bool with_ties() const noexcept { return q_->with_ties; }
    RefList<ast::Cte, CteRef> with() const noexcept { return RefList<ast::Cte, CteRef>(q_->with); }
    bool recursive() const noexcept { return q_->recursive; }
    bool locking() const noexcept { return q_->locking; }
    ast::Pos pos() const noexcept { return q_->pos; }

    // B3a–B3d's way to what has not moved (a query kept, copied or rewritten).
    const ast::Query& ast() const noexcept { return *q_; }

private:
    const ast::Query* q_{};
};

inline QueryRef CteRef::query() const noexcept { return c_->query; }
inline QueryRef RangeRef::query() const noexcept { return t_->query; }

}   // namespace memoria::sql
