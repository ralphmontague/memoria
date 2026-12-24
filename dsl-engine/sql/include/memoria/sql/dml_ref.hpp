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

// M4 B4a (docs/sql-binder-writ-design.md): the session's reading of a DML statement, as
// B3a's QueryRef is of a query. DmlRef (INSERT, UPDATE, DELETE, MERGE), ConflictRef (ON
// CONFLICT), WhenRef (a MERGE's WHEN clause), SetRef (a SET item): ast::Stmt's,
// OnConflict's, MergeWhen's fields as accessors of the same names, borrowing (the
// statement outlives them). An expression reads as an ExprH (a maker builds on it); a
// list as RefList, NameRefs, Exprs, ExprRows or Positions. `ast()` is the way to what is
// copied or rewritten (MERGE's passes, a view's ON CONFLICT), until B4d.
// Included by ast.hpp at its end (after ast::Stmt).
#pragma once

#include <memoria/sql/query_ref.hpp>

namespace memoria::sql {

// Places in the text (a column list's, a SET list's): a vector's.
class Positions {
public:
    Positions() = default;
    explicit Positions(const std::vector<ast::Pos>& v) noexcept: v_(&v) {}
    size_t size() const noexcept { return v_ ? v_->size() : 0; }
    bool empty() const noexcept { return size() == 0; }
    ast::Pos operator[](size_t i) const noexcept { return (*v_)[i]; }
    // A place, 0 past the list's end (an item's place when it has one).
    ast::Pos at_or_none(size_t i) const noexcept { return i < size() ? (*v_)[i] : ast::Pos{}; }

private:
    const std::vector<ast::Pos>* v_{};
};

// A SET item: a column's name and its value (UPDATE's, ON CONFLICT DO UPDATE's, a WHEN
// clause's).
class SetRef {
public:
    SetRef(const std::pair<std::string, ExprH>& s) noexcept: s_(&s) {}
    // B4a: no L2 form yet (B4b's); a list of them reads its AST.
    [[noreturn]] static SetRef of_l2(l2::Map) noexcept { std::terminate(); }
    void operator&() const = delete("a SetRef is read, not kept");
    TextRef name() const noexcept { return std::string_view(s_->first); }
    const ExprH& expr() const noexcept { return s_->second; }
    // `const auto [name, e] = set`: as the pair it replaced.
    template <size_t I>
    decltype(auto) get() const noexcept
    {
        if constexpr (I == 0) return name();
        else return expr();
    }

private:
    const std::pair<std::string, ExprH>* s_{};
};
using SetRefs = RefList<std::pair<std::string, ExprH>, SetRef>;
}   // namespace memoria::sql

template <>
struct std::tuple_size<memoria::sql::SetRef>: std::integral_constant<size_t, 2> {};
template <>
struct std::tuple_element<0, memoria::sql::SetRef> {
    using type = memoria::sql::TextRef;
};
template <>
struct std::tuple_element<1, memoria::sql::SetRef> {
    using type = const memoria::sql::ExprH&;
};

namespace memoria::sql {

using Items = RefList<ast::SelectItem, ItemRef>;
using Ctes = RefList<ast::Cte, CteRef>;
using NameLists = RefList<std::vector<std::string>, NameRefs>;

class ConflictRef {
public:
    ConflictRef() = default;
    ConflictRef(const ast::OnConflict* c) noexcept: c_(c) {}
    explicit operator bool() const noexcept { return c_ != nullptr; }
    void operator&() const = delete("a ConflictRef is read, not kept");
    NameRefs cols() const noexcept { return NameRefs(c_->cols); }
    // A key's expression (its `cols` entry empty) or none.
    Exprs exprs() const noexcept { return Exprs(c_->exprs); }
    const ExprH& index_where() const noexcept { return c_->index_where; }
    TextRef constraint() const noexcept { return std::string_view(c_->constraint); }
    bool update() const noexcept { return c_->update; }
    SetRefs sets() const noexcept { return SetRefs(c_->sets); }
    const ExprH& where() const noexcept { return c_->where; }
    // Whether it names its arbiter (a column list, a constraint) or updates.
    bool infers() const noexcept { return update() || !cols().empty() || !constraint().empty(); }
    const ast::OnConflict& ast() const noexcept { return *c_; }

private:
    const ast::OnConflict* c_{};
};

class WhenRef {
public:
    WhenRef(const ast::MergeWhen& w) noexcept: w_(&w) {}
    [[noreturn]] static WhenRef of_l2(l2::Map) noexcept { std::terminate(); }   // B4a: as SetRef's
    void operator&() const = delete("a WhenRef's identity is id(), not its address");
    char match() const noexcept { return w_->match; }
    const ExprH& cond() const noexcept { return w_->cond; }
    char action() const noexcept { return w_->action; }
    SetRefs sets() const noexcept { return SetRefs(w_->sets); }
    Positions set_pos() const noexcept { return Positions(w_->set_pos); }
    NameRefs cols() const noexcept { return NameRefs(w_->cols); }
    Positions col_pos() const noexcept { return Positions(w_->col_pos); }
    Exprs values() const noexcept { return Exprs(w_->values); }
    bool default_values() const noexcept { return w_->default_values; }
    char overriding() const noexcept { return w_->overriding; }
    ast::Pos pos() const noexcept { return w_->pos; }
    const void* id() const noexcept { return w_; }
    const ast::MergeWhen& ast() const noexcept { return *w_; }

private:
    const ast::MergeWhen* w_{};
};
using Whens = RefList<ast::MergeWhen, WhenRef>;

class DmlRef {
public:
    DmlRef(const ast::Stmt& s) noexcept: s_(&s) {}   // implicit: what has not moved passes an ast::Stmt
    void operator&() const = delete("a DmlRef is read, not kept: hold the statement");
    ast::SK kind() const noexcept { return s_->kind; }
    ast::Pos pos() const noexcept { return s_->pos; }
    // The target: its schema (empty: by the search path), name, place, alias.
    TextRef schema() const noexcept { return std::string_view(s_->schema); }
    TextRef name() const noexcept { return std::string_view(s_->name); }
    ast::Pos name_pos() const noexcept { return s_->name_pos; }
    TextRef alias() const noexcept { return std::string_view(s_->alias); }
    bool only() const noexcept { return s_->only; }
    // INSERT's columns: their names, places, field paths (t(c.f)), subscripts (t(a[i])).
    NameRefs cols() const noexcept { return NameRefs(s_->cols); }
    Positions col_pos() const noexcept { return Positions(s_->col_pos); }
    NameLists col_fields() const noexcept { return NameLists(s_->col_fields); }
    ExprRows col_subs() const noexcept { return ExprRows(s_->col_subs); }
    // INSERT's source; MERGE's join (its passes').
    QueryRef query() const noexcept { return s_->query ? *s_->query : QueryRef(); }
    char overriding() const noexcept { return s_->overriding; }
    // UPDATE's SET items and their names' places.
    SetRefs sets() const noexcept { return SetRefs(s_->sets); }
    Positions set_pos() const noexcept { return Positions(s_->set_pos); }
    // UPDATE's FROM, DELETE's USING; MERGE's USING.
    Ranges from() const noexcept { return Ranges(s_->from); }
    const ExprH& where() const noexcept { return s_->where; }
    ConflictRef on_conflict() const noexcept { return ConflictRef(s_->on_conflict.get()); }
    Items returning() const noexcept { return Items(s_->returning); }
    Whens merge_whens() const noexcept { return Whens(s_->merge_whens); }
    Ctes with() const noexcept { return Ctes(s_->with); }
    bool with_recursive() const noexcept { return s_->with_recursive; }
    // A MERGE's pass (run_merge's statements): an UPDATE's or DELETE's rows' policies are
    // errors; an INSERT's query's last `merge_pass` columns its source's, read by
    // RETURNING as `merge_pass_qual`.
    bool merge_action() const noexcept { return s_->merge_action; }
    size_t merge_pass() const noexcept { return s_->merge_pass; }
    TextRef merge_pass_qual() const noexcept { return std::string_view(s_->merge_pass_qual); }

    // B4a–B4c's way to what is copied or rewritten (until B4d).
    const ast::Stmt& ast() const noexcept { return *s_; }

private:
    const ast::Stmt* s_{};
};

}   // namespace memoria::sql
