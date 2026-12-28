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
// B6e3a: each reads an L2 item (`of_l2`, lib/ir/l3.logos's Query, Item, RelName, ...)
// only; the AST (lib/ir/ast.hpp) is the writer's input, and its bridges make one of what
// a reader reads.
// Included by expr_ref.hpp at its end (ExprRef's query(), over() and agg_order() are these).
#pragma once

#include <memoria/sql/expr_ref.hpp>

namespace memoria::sql {

namespace l2 {
namespace code {
inline constexpr uint64_t Name = 0x3000000000006ull, TypeRef = 0x3000000000009ull, SortKey = 0x300000000001bull,
                          WindowDef = 0x300000000001cull, FrameBound = 0x300000000001dull, Query = 0x3000000000040ull,
                          Cte = 0x3000000000042ull, GroupingSet = 0x3000000000043ull, QueryRange = 0x3000000000047ull,
                          JoinRange = 0x3000000000048ull, FuncRange = 0x3000000000049ull, ColDefName = 0x300000000004aull,
                          Item = 0x300000000004eull, RelName = 0x300000000004full, JsonTableCol = 0x3000000000050ull,
                          JsonTableRange = 0x3000000000051ull, ProgramRange = 0x300000000007dull;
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
struct L2Element<RefList<TextRef>> {   // a Names item: its names at key 1 (B4)
    static RefList<TextRef> of(l2::Map m) noexcept;
};
template <>
struct L2Element<ExprRef::Args> {   // a Row
    static ExprRef::Args of(l2::Map m) noexcept { return ExprRef::Args(std::initializer_list<l2::Map>{}, l2::seq(m, 1)); }
};

// A list of a query's parts read as R (each made of its element): an L2 sequence's
// (B6e3: L2's alone).
template <typename R>
class RefList {
public:
    class iterator {
    public:
        using value_type = R;
        using difference_type = std::ptrdiff_t;
        iterator() = default;
        iterator(logos::writ::ArrayRef a, size_t i) noexcept: a_(a), i_(i) {}
        R operator*() const noexcept { return L2Element<R>::of(l2::at(a_, i_)); }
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
        logos::writ::ArrayRef a_{};
        size_t i_{};
    };

    RefList() = default;
    explicit RefList(logos::writ::ArrayRef a) noexcept: a_(a) {}
    size_t size() const noexcept { return size_t(a_.size()); }
    bool empty() const noexcept { return size() == 0; }
    R operator[](size_t i) const noexcept { return L2Element<R>::of(l2::at(a_, i)); }
    R front() const noexcept { return (*this)[0]; }
    R back() const noexcept { return (*this)[size() - 1]; }
    iterator begin() const noexcept { return iterator(a_, 0); }
    iterator end() const noexcept { return iterator(a_, size()); }
    // As the vector it reads (a copy), for what keeps one.
    std::vector<std::string> strings() const
        requires std::same_as<R, TextRef>
    {
        std::vector<std::string> r;
        r.reserve(size());
        for (TextRef t: *this) r.emplace_back(t);
        return r;
    }

private:
    logos::writ::ArrayRef a_{};
};

using NameRefs = RefList<TextRef>;
inline NameRefs L2Element<NameRefs>::of(l2::Map m) noexcept { return NameRefs(l2::seq(m, 1)); }
using Exprs = ExprRef::Args;

class QueryRef;
class DmlRef;   // dml_ref.hpp's

class SortRef {
public:
    static SortRef of_l2(l2::Map m) noexcept { return SortRef(m); }
    void operator&() const = delete("a SortRef is read, not kept: its identity is its expr()'s");
    ExprRef expr() const noexcept { return ExprRef::of_l2(l2::child(m_, 1)); }
    bool desc() const noexcept { return l2::has(m_, 2); }
    int nulls() const noexcept { return l2::num<uint8_t>(m_, 3, 0); }

private:
    explicit SortRef(l2::Map m) noexcept: m_(m) {}
    l2::Map m_{};
};

// A window: an OVER's, or a WINDOW clause's entry (its name; an OVER's none).
class WindowRef {
public:
    WindowRef() = default;
    static WindowRef of_l2(l2::Map m) noexcept
    {
        WindowRef r;
        r.m_ = m;
        return r;
    }

    explicit operator bool() const noexcept { return !m_.is_null(); }
    void operator&() const = delete("a WindowRef is read, not kept");

    // A frame's bound, read.
    struct Bound {
        BoundKind kind{BoundKind::current};
        ExprRef n;
        Pos pos{};
    };

    TextRef name() const noexcept { return TextRef(l2::str(m_, 1)); }
    Exprs partition() const noexcept;
    Sorts order() const noexcept { return Sorts(l2::seq(m_, 4)); }
    FrameMode mode() const noexcept { return FrameMode(l2::num<uint8_t>(m_, 5, 0)); }
    Bound start() const noexcept { return bound(true); }
    Bound end() const noexcept { return bound(false); }
    char exclude() const noexcept { return char(l2::num<uint8_t>(m_, 8, 0)); }
    bool between() const noexcept { return l2::has(m_, 9); }
    TextRef ref() const noexcept { return TextRef(l2::str(m_, 2)); }
    bool bare() const noexcept { return l2::has(m_, 10); }
    Pos pos() const noexcept { return l2::num<uint32_t>(m_, l2::Pos, 0); }

    // The window as an WindowDef (the binder's resolution makes new ones of it): an
    // L2 item's expressions the handles they are, `doc` keeping them (none: borrowed, the
    // statement's document outlives it).
    WindowDef def(const std::shared_ptr<const void>& doc = nullptr) const;
    bool is_l2() const noexcept { return !m_.is_null(); }

private:
    Bound bound(bool start) const noexcept
    {
        const uint8_t k = start ? 6 : 7;
        if (!l2::has(m_, k)) return Bound{start ? BoundKind::unbounded_preceding : BoundKind::current, ExprRef(), 0};
        const l2::Map b = l2::child(m_, k);
        return Bound{BoundKind(l2::num<uint8_t>(b, 1, 0)), l2::has(b, 2) ? ExprRef::of_l2(l2::child(b, 2)) : ExprRef(),
                     l2::num<uint32_t>(b, l2::Pos, 0)};
    }

    l2::Map m_{};
};
using Windows = RefList<WindowRef>;

class ItemRef {
public:
    static ItemRef of_l2(l2::Map m) noexcept { return ItemRef(m); }
    void operator&() const = delete("an ItemRef's identity is id(), not its address");
    ExprRef expr() const noexcept { return (l2::has(m_, 1) ? ExprRef::of_l2(l2::child(m_, 1)) : ExprRef()); }
    TextRef alias() const noexcept { return TextRef(l2::str(m_, 2)); }
    bool star() const noexcept { return l2::has(m_, 3); }
    TextRef star_qual() const noexcept { return TextRef(l2::str(m_, 4)); }
    Pos pos() const noexcept { return l2::num<uint32_t>(m_, l2::Pos, 0); }
    // Identity: the binder's record keys a star by it.
    const void* id() const noexcept { return static_cast<const void*>(m_.ptr()); }

private:
    explicit ItemRef(l2::Map m) noexcept: m_(m) {}
    l2::Map m_{};
};

class CteRef {
public:
    static CteRef of_l2(l2::Map m) noexcept { return CteRef(m); }
    void operator&() const = delete("a CteRef's identity is id(), not its address");
    TextRef name() const noexcept { return TextRef(l2::str(m_, 1)); }
    NameRefs cols() const noexcept { return NameRefs(l2::seq(m_, 2)); }
    QueryRef query() const noexcept;
    // B4b: its statement read as DML (dml_ref.hpp's); none for a query.
    DmlRef stmt() const noexcept;
    // A data-modifying WITH query: the AST's statement, or L2's mark of a nested one (B2c4c).
    bool modifies() const noexcept { return l2::has(m_, 4); }
    Pos pos() const noexcept { return l2::num<uint32_t>(m_, l2::Pos, 0); }
    const void* id() const noexcept { return static_cast<const void*>(m_.ptr()); }

private:
    explicit CteRef(l2::Map m) noexcept: m_(m) {}
    l2::Map m_{};
};

struct ProgramInputRef;

class RangeRef {
public:
    RangeRef() = default;
    static RangeRef of_l2(l2::Map m) noexcept
    {
        RangeRef r;
        r.m_ = m;
        return r;
    }

    explicit operator bool() const noexcept { return !m_.is_null(); }
    void operator&() const = delete("a RangeRef's identity is id(), not its address");
    const void* id() const noexcept { return static_cast<const void*>(m_.ptr()); }
    friend bool operator==(RangeRef a, RangeRef b) noexcept { return a.id() == b.id(); }
    bool is_l2() const noexcept { return !m_.is_null(); }

    RangeKind kind() const noexcept
    {
        switch (code()) {
            case l2::code::QueryRange: return RangeKind::subquery;
            case l2::code::JoinRange: return RangeKind::join;
            case l2::code::FuncRange:
            case l2::code::JsonTableRange: return RangeKind::function;
            case l2::code::ProgramRange: return RangeKind::program;
            default: return RangeKind::table;
        }
    }
    Pos pos() const noexcept { return l2::num<uint32_t>(m_, l2::Pos, 0); }
    const void* doc() const noexcept { return m_.holder(); }   // its document's identity
    Pos name_end() const noexcept { return l2::num<uint32_t>(m_, 42, 0); }
    TextRef schema() const noexcept
    {
        switch (code()) {
            case l2::code::RelName: return l2::str(m_, 1);
            case l2::code::FuncRange: return l2::str(m_, 7);
            case l2::code::QueryRange: return l2::str(m_, 6);   // run_merge's: its table's
            default: return std::string_view();
        }
    }
    TextRef name() const noexcept
    {
        switch (code()) {
            case l2::code::RelName: return l2::str(m_, 2);
            case l2::code::FuncRange: return l2::str(l2::child(m_, 1), 1);
            case l2::code::JsonTableRange: return std::string_view("json_table");
            default: return std::string_view();
        }
    }
    TextRef alias() const noexcept { return TextRef(l2::str(m_, alias_key())); }
    NameRefs col_aliases() const noexcept { return NameRefs(l2::seq(m_, alias_key() + 1)); }
    QueryRef query() const noexcept;
    JoinKind join() const noexcept { return JoinKind(code() == l2::code::JoinRange ? l2::num<uint8_t>(m_, 1, 0) : 0); }
    RangeRef left() const noexcept { return join_side(2); }
    RangeRef right() const noexcept { return join_side(3); }
    ExprRef on() const noexcept
    {
        return code() == l2::code::JoinRange && l2::has(m_, 4) ? ExprRef::of_l2(l2::child(m_, 4)) : ExprRef();
    }
    NameRefs using_cols() const noexcept
    {
        return code() == l2::code::JoinRange ? NameRefs(l2::seq(m_, 5)) : NameRefs();
    }
    bool natural() const noexcept { return code() == l2::code::JoinRange && l2::has(m_, 6); }
    bool lateral() const noexcept
    {
        switch (code()) {
            case l2::code::QueryRange: return l2::has(m_, 4);
            case l2::code::FuncRange: return l2::has(m_, 8);
            default: return false;
        }
    }
    ExprRef::Args args() const noexcept
    {
        return ExprRef::Args(std::initializer_list<l2::Map>{}, code() == l2::code::FuncRange ? l2::seq(l2::child(m_, 1), 2) : logos::writ::ArrayRef());
    }
    NameRefs arg_names() const noexcept
    {
        return code() == l2::code::FuncRange ? NameRefs(l2::seq(l2::child(m_, 1), 5)) : NameRefs();
    }
    std::vector<Pos> arg_name_pos() const;
    int variadic() const noexcept
    {
        return code() == l2::code::FuncRange ? l2::num<int32_t>(l2::child(m_, 1), 6, -1) : -1;
    }
    // S9: a stored call's function by its RID (0: by its name).
    uint64_t fn_rid() const noexcept
    {
        return code() == l2::code::FuncRange ? l2::num<uint64_t>(l2::child(m_, 1), 7, 0) : 0;
    }
    bool ordinality() const noexcept { return code() == l2::code::FuncRange && l2::has(m_, 6); }
    bool only() const noexcept { return code() == l2::code::RelName && l2::has(m_, 5); }
    // JSON_TABLE's (J4.3): an AST range's, or one made of an L2 JsonTableRange (B3d4; its
    // expressions the items they are, `doc` keeping their document; a column's function an
    // AST node, its holes put back). Hold the pointer.
    bool has_jtable() const noexcept { return code() == l2::code::JsonTableRange; }
    std::shared_ptr<JsonTable> jtable(const std::shared_ptr<const void>& doc = nullptr) const;
    std::vector<RangeColDef> col_defs() const;
    bool has_col_defs() const noexcept { return code() == l2::code::FuncRange && l2::has(m_, 5); }
    Pos col_defs_pos() const noexcept { return (code() == l2::code::FuncRange ? l2::num<uint32_t>(m_, 43, 0) : 0); }
    // V-a: a Datalog program's text, its .table's queries, its output's columns (kinds: a byte
    // a column, n, f or s), and where the text begins in the statement and how it is quoted.
    TextRef program_text() const noexcept { return is_program() ? l2::str(m_, 1) : std::string_view(); }
    std::vector<ProgramInputRef> program_inputs() const;
    NameRefs program_cols() const noexcept { return is_program() ? NameRefs(l2::seq(m_, 5)) : NameRefs(); }
    TextRef program_kinds() const noexcept { return is_program() ? l2::str(m_, 6) : std::string_view(); }
    Pos program_at() const noexcept { return is_program() ? l2::num<uint32_t>(m_, 43, 0) : 0; }
    uint8_t program_quote() const noexcept { return is_program() ? l2::num<uint8_t>(m_, 44, 0) : 0; }


private:
    uint64_t code() const noexcept { return m_.schema_type_code(); }
    bool is_program() const noexcept { return code() == l2::code::ProgramRange; }
    // An L2 range's alias key; its column aliases' is the next.
    uint8_t alias_key() const noexcept
    {
        switch (code()) {
            case l2::code::RelName: return 3;
            case l2::code::JoinRange: return 7;
            case l2::code::JsonTableRange: return 10;
            default: return 2;   // QueryRange, FuncRange, ProgramRange
        }
    }
    RangeRef join_side(uint8_t k) const noexcept { return code() == l2::code::JoinRange ? of_l2(l2::child(m_, k)) : RangeRef(); }

    l2::Map m_{};
};
using Ranges = RefList<RangeRef>;
using ExprRows = RefList<ExprRef::Args>;

class ModifyRef;

// S20 (docs/sql-stored-expressions-design.md): a locking clause, a name after its OF.
class LockNameRef {
public:
    static LockNameRef of_l2(l2::Map m) noexcept { return LockNameRef(m); }
    void operator&() const = delete("a LockNameRef is read, not kept");
    TextRef schema() const noexcept { return TextRef(l2::str(m_, 1)); }
    TextRef name() const noexcept { return TextRef(l2::str(m_, 2)); }
    Pos pos() const noexcept { return l2::num<uint32_t>(m_, l2::Pos, 0); }

private:
    explicit LockNameRef(l2::Map m) noexcept: m_(m) {}
    l2::Map m_{};
};

class RowLockRef {
public:
    static RowLockRef of_l2(l2::Map m) noexcept { return RowLockRef(m); }
    void operator&() const = delete("a RowLockRef is read, not kept");
    uint8_t strength() const noexcept { return l2::num<uint8_t>(m_, 1, 0); }
    uint8_t wait() const noexcept { return l2::num<uint8_t>(m_, 2, 0); }
    RefList<LockNameRef> of() const noexcept { return RefList<LockNameRef>(l2::seq(m_, 4)); }   // (none: every range)
    std::string_view words() const noexcept
    {
        static constexpr std::string_view w[] = {"", "FOR KEY SHARE", "FOR SHARE", "FOR NO KEY UPDATE", "FOR UPDATE"};
        return w[strength() < std::size(w) ? strength() : 0];
    }
    std::string_view wait_words() const noexcept { return wait() == 2 ? " NOWAIT" : wait() == 1 ? " SKIP LOCKED" : ""; }

private:
    explicit RowLockRef(l2::Map m) noexcept: m_(m) {}
    l2::Map m_{};
};

// Whether a locking clause's name is a range's: its alias, else its name (with its schema as
// FROM has it).
inline bool names_range(LockNameRef n, RangeRef t) noexcept
{
    if (!t.alias().empty()) return n.schema().empty() && n.name() == t.alias();
    return n.name() == t.name() && !t.name().empty() && (n.schema().empty() || n.schema() == t.schema());
}

class QueryRef {
public:
    QueryRef() = default;
    static QueryRef of_l2(l2::Map m) noexcept
    {
        QueryRef r;
        r.m_ = m;
        return r;
    }

    explicit operator bool() const noexcept { return !m_.is_null(); }
    void operator&() const = delete("a QueryRef's identity is id(), not its address");
    // Identity: the binder's record keys a query's outputs by it.
    const void* id() const noexcept { return static_cast<const void*>(m_.ptr()); }
    friend bool operator==(QueryRef a, QueryRef b) noexcept { return a.id() == b.id(); }
    bool is_l2() const noexcept { return !m_.is_null(); }
    l2::Map l2_map() const noexcept { return m_; }

    SetOp op() const noexcept { return SetOp(l2::num<uint8_t>(m_, 3, 0)); }
    bool all() const noexcept { return l2::has(m_, 4); }
    QueryRef left() const noexcept { return opt(5); }
    QueryRef right() const noexcept { return opt(6); }
    bool is_values() const noexcept { return l2::has(m_, 7); }
    ExprRows values() const noexcept { return ExprRows(l2::seq(m_, 7)); }
    bool distinct() const noexcept { return l2::has(m_, 8); }
    Exprs distinct_on() const noexcept { return Exprs(std::initializer_list<l2::Map>{}, l2::seq(m_, 9)); }
    RefList<ItemRef> items() const noexcept
    {
        return RefList<ItemRef>(l2::seq(m_, 22));
    }
    Ranges from() const noexcept { return Ranges(l2::seq(m_, 11)); }
    ExprRef where() const noexcept { return expr(12); }
    Exprs group() const noexcept { return Exprs(std::initializer_list<l2::Map>{}, l2::seq(m_, 13)); }
    // GROUP BY's sets of its expressions' indexes (empty: a plain GROUP BY).
    std::vector<std::vector<int>> grouping_sets() const;
    bool has_grouping_sets() const noexcept { return l2::has(m_, 14); }
    ExprRef having() const noexcept { return expr(15); }
    Windows windows() const noexcept { return Windows(l2::seq(m_, 16)); }
    Sorts order() const noexcept { return Sorts(l2::seq(m_, 17)); }
    ExprRef limit() const noexcept { return expr(18); }
    ExprRef offset() const noexcept { return expr(19); }
    bool with_ties() const noexcept { return l2::has(m_, 20); }
    bool is_return() const noexcept { return l2::has(m_, 23); }   // BEGIN ATOMIC's RETURN expr
    ModifyRef modify() const noexcept;   // S9c: a query that writes, what it does (none: it reads)
    RefList<CteRef> with() const noexcept { return RefList<CteRef>(l2::seq(m_, 1)); }
    bool recursive() const noexcept { return l2::has(m_, 2); }
    bool locking() const noexcept { return l2::has(m_, 25); }
    RefList<RowLockRef> locks() const noexcept { return RefList<RowLockRef>(l2::seq(m_, 25)); }   // FOR UPDATE | SHARE ...
    Pos pos() const noexcept { return l2::num<uint32_t>(m_, l2::Pos, 0); }


private:
    QueryRef opt(uint8_t k) const noexcept { return l2::has(m_, k) ? of_l2(l2::child(m_, k)) : QueryRef(); }
    ExprRef expr(uint8_t k) const noexcept { return l2::has(m_, k) ? ExprRef::of_l2(l2::child(m_, k)) : ExprRef(); }

    l2::Map m_{};
};

// S9c (docs/sql-stored-queries-design.md, Q13): a column assigned, a MERGE's WHEN clause,
// what a query that writes does (lib/ir/l3.logos's Assign, ModifyWhen, Modify).
class AssignRef {
public:
    static AssignRef of_l2(l2::Map m) noexcept { return AssignRef(m); }
    void operator&() const = delete("an AssignRef is read, not kept");
    const void* id() const noexcept { return static_cast<const void*>(m_.ptr()); }
    int32_t attnum() const noexcept { return l2::num<int32_t>(m_, 1, 0); }
    TextRef name() const noexcept { return TextRef(l2::str(m_, 2)); }
    ExprRef value() const noexcept { return l2::has(m_, 3) ? ExprRef::of_l2(l2::child(m_, 3)) : ExprRef(); }
    NameRefs fields() const noexcept { return NameRefs(l2::seq(m_, 4)); }
    Exprs subs() const noexcept { return Exprs(std::initializer_list<l2::Map>{}, l2::seq(m_, 5)); }

private:
    explicit AssignRef(l2::Map m) noexcept: m_(m) {}
    l2::Map m_{};
};
using Assigns = RefList<AssignRef>;

class ModifyWhenRef {
public:
    static ModifyWhenRef of_l2(l2::Map m) noexcept { return ModifyWhenRef(m); }
    void operator&() const = delete("a ModifyWhenRef is read, not kept");
    char match() const noexcept { return char(l2::num<uint8_t>(m_, 1, 0)); }
    ExprRef cond() const noexcept { return l2::has(m_, 2) ? ExprRef::of_l2(l2::child(m_, 2)) : ExprRef(); }
    char action() const noexcept { return char(l2::num<uint8_t>(m_, 3, 0)); }
    Assigns sets() const noexcept { return Assigns(l2::seq(m_, 4)); }
    char overriding() const noexcept { return char(l2::num<uint8_t>(m_, 5, 0)); }

private:
    explicit ModifyWhenRef(l2::Map m) noexcept: m_(m) {}
    l2::Map m_{};
};

class ModifyRef {
public:
    ModifyRef() = default;
    static ModifyRef of_l2(l2::Map m) noexcept
    {
        ModifyRef r;
        r.m_ = m;
        return r;
    }
    explicit operator bool() const noexcept { return !m_.is_null(); }
    void operator&() const = delete("a ModifyRef is read, not kept");
    char command() const noexcept { return char(l2::num<uint8_t>(m_, 1, 0)); }
    Assigns sets() const noexcept { return Assigns(l2::seq(m_, 2)); }
    char overriding() const noexcept { return char(l2::num<uint8_t>(m_, 3, 0)); }
    QueryRef source() const noexcept { return l2::has(m_, 4) ? QueryRef::of_l2(l2::child(m_, 4)) : QueryRef(); }
    char conflict() const noexcept { return char(l2::num<uint8_t>(m_, 5, 0)); }
    Exprs keys() const noexcept { return Exprs(std::initializer_list<l2::Map>{}, l2::seq(m_, 6)); }
    ExprRef keys_cond() const noexcept { return expr(7); }
    TextRef constraint() const noexcept { return TextRef(l2::str(m_, 8)); }
    Assigns conflict_sets() const noexcept { return Assigns(l2::seq(m_, 10)); }
    ExprRef conflict_cond() const noexcept { return expr(11); }
    RefList<ModifyWhenRef> whens() const noexcept { return RefList<ModifyWhenRef>(l2::seq(m_, 12)); }

private:
    ExprRef expr(uint8_t k) const noexcept { return l2::has(m_, k) ? ExprRef::of_l2(l2::child(m_, k)) : ExprRef(); }
    l2::Map m_{};
};
inline ModifyRef QueryRef::modify() const noexcept { return l2::has(m_, 24) ? ModifyRef::of_l2(l2::child(m_, 24)) : ModifyRef(); }

inline QueryRef CteRef::query() const noexcept { return QueryRef::of_l2(l2::child(m_, 3)); }
inline QueryRef RangeRef::query() const noexcept
{
    return code() == l2::code::QueryRange ? QueryRef::of_l2(l2::child(m_, 1)) : QueryRef();
}

struct ProgramInputRef {
    QueryRef query;
    std::string_view words;   // of NULL, a byte a column: - nothing, v a value, n left out
};

inline std::vector<ProgramInputRef> RangeRef::program_inputs() const
{
    std::vector<ProgramInputRef> r;
    if (!is_program()) return r;
    const auto xs = l2::seq(m_, 4);
    for (uint64_t i = 0; i < xs.size(); i++) {
        const l2::Map m = l2::at(xs, i);
        r.push_back({QueryRef::of_l2(l2::child(m, 1)), l2::str(m, 2)});
    }
    return r;
}

inline std::vector<Pos> RangeRef::arg_name_pos() const
{
    std::vector<Pos> r;
    if (code() != l2::code::FuncRange) return r;
    const l2::Map f = l2::child(m_, 1);
    if (!l2::has(f, 5)) return r;
    r.assign(l2::seq(f, 5).size(), 0);
    const auto ps = l2::seq(f, 44);
    for (uint64_t i = 0; i < ps.size() && i < r.size(); i++) r[i] = Pos(logos::idl::Wire<int64_t>::read(ps.get(i), ps.holder()));
    return r;
}

// An L2 TypeRef's TypeName (its name as written).
inline TypeName type_name_of_l2(l2::Map t)
{
    TypeName r;
    r.name = std::string(l2::str(t, 1));
    r.m1 = l2::num<int32_t>(t, 2, -1);
    r.m2 = l2::num<int32_t>(t, 3, NoMod);
    r.collation = std::string(l2::str(t, 4));
    r.pos = l2::num<uint32_t>(t, 40, 0);
    r.coll_pos = l2::num<uint32_t>(t, 43, 0);
    return r;
}

inline std::vector<RangeColDef> RangeRef::col_defs() const
{
    std::vector<RangeColDef> r;
    if (code() != l2::code::FuncRange) return r;
    const auto ds = l2::seq(m_, 5);
    for (uint64_t i = 0; i < ds.size(); i++) {
        const l2::Map d = l2::at(ds, i);
        r.push_back(RangeColDef{std::string(l2::str(d, 1)), type_name_of_l2(l2::child(d, 2))});
    }
    return r;
}

inline std::vector<std::vector<int>> QueryRef::grouping_sets() const
{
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
    return Exprs(std::initializer_list<l2::Map>{}, l2::seq(m_, 3));
}

inline WindowDef WindowRef::def(const std::shared_ptr<const void>& doc) const
{
    WindowDef d;
    for (ExprRef x: partition()) d.partition.push_back(operand_of(x, doc));
    for (const SortRef o: order()) d.order.push_back(OrderItem{operand_of(o.expr(), doc), o.desc(), o.nulls()});
    d.mode = mode();
    const Bound s = start(), e = end();
    d.start = FrameBound{s.kind, operand_of(s.n, doc), s.pos};
    d.end = FrameBound{e.kind, operand_of(e.n, doc), e.pos};
    d.exclude = exclude();
    d.between = between();
    d.ref = std::string(ref());
    d.bare = bare();
    d.pos = pos();
    return d;
}

inline std::vector<ExprH> exprs_ast(Exprs xs, const std::shared_ptr<const void>& doc)
{
    std::vector<ExprH> r;
    r.reserve(xs.size());
    for (ExprRef x: xs) r.push_back(operand_of(x, doc));
    return r;
}


// An L2 JsonFormat's, JsonBehavior's reading.
inline JsonFormat json_format_of_l2(l2::Map f)
{
    JsonFormat r;
    if (f.is_null()) return r;
    r.json = l2::has(f, 1);
    r.encoding = std::string(l2::str(f, 2));
    r.pos = l2::num<uint32_t>(f, l2::Pos, 0);
    r.enc_pos = l2::num<uint32_t>(f, 43, 0);
    return r;
}
inline JsonClause::Behavior json_behavior_of_l2(l2::Map b)
{
    JsonClause::Behavior r;
    if (b.is_null()) return r;
    r.kind = std::string(l2::str(b, 1));
    r.def = l2::num<int32_t>(b, 2, -1);
    r.pos = l2::num<uint32_t>(b, l2::Pos, 0);
    return r;
}

inline std::shared_ptr<JsonClause> ExprRef::json() const
{
    if (code() != l2::code::Json) return nullptr;
    // As l3.cpp's Reader makes it (B1's law holds the two alike).
    auto j = std::make_shared<JsonClause>();
    j->form = std::string(l2::str(m_, 2));
    if (l2::has(m_, 5)) {
        const auto fs = l2::seq(m_, 5);
        for (uint64_t i = 0; i < fs.size(); i++) j->formats.push_back(json_format_of_l2(l2::at(fs, i)));
    }
    else {
        j->formats.assign(l2::seq(m_, 3).size() + l2::seq(m_, 21).size(), JsonFormat{});   // B3d4: the holes' too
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

// ExprRef's parts that are these (expr_ref.hpp declares them).
inline QueryRef ExprRef::query() const noexcept
{
    switch (code()) {
        case l2::code::SubLink: return QueryRef::of_l2(l2::child(m_, 6));
        case l2::code::Json: return l2::has(m_, 17) ? QueryRef::of_l2(l2::child(m_, 17)) : QueryRef();
        default: return QueryRef();
    }
}
inline WindowRef ExprRef::over() const noexcept
{
    switch (code()) {
        case l2::code::Func: return l2::has(m_, 8) ? WindowRef::of_l2(l2::child(m_, 8)) : WindowRef();
        case l2::code::Json: return l2::has(m_, 20) ? WindowRef::of_l2(l2::child(m_, 20)) : WindowRef();
        default: return WindowRef();
    }
}
inline Sorts ExprRef::agg_order() const noexcept
{
    switch (code()) {
        case l2::code::Func: return Sorts(l2::seq(m_, 10));
        case l2::code::Json: return Sorts(l2::seq(m_, 18));
        default: return Sorts();
    }
}

// ---- M4 B3d2: a statement's query, as ExprH is an expression: an L2 query and what keeps
// its document (B6e3a: nothing else). Read as a QueryRef (`*`, `->`); a maker makes an AST
// of it with query_ast (lib/ir/ast.hpp).
class QueryH {
public:
    QueryH() = default;
    QueryH(std::nullptr_t) noexcept {}
    static QueryH l2(std::shared_ptr<const void> doc, QueryRef q) noexcept
    {
        QueryH h;
        h.doc_ = std::move(doc);
        h.r_ = q;
        return h;
    }
    QueryH& operator=(std::nullptr_t) noexcept
    {
        r_ = QueryRef();
        doc_.reset();
        return *this;
    }

    explicit operator bool() const noexcept { return bool(r_); }
    const QueryRef& operator*() const noexcept { return r_; }
    const QueryRef* operator->() const noexcept { return std::addressof(r_); }
    operator QueryRef() const noexcept { return r_; }
    QueryRef ref() const noexcept { return r_; }
    // Its query's document (none: a query of a document another keeps).
    const std::shared_ptr<const void>& doc() const noexcept { return doc_; }

    const void* get() const = delete("B3d2: ->id() for a QueryH's identity");

private:
    QueryRef r_;
    std::shared_ptr<const void> doc_;
};

// ---- M4 B3d4: JSON_TABLE of an L2 range.

inline std::vector<JsonTableCol> json_table_cols_of_l2(logos::writ::ArrayRef cs, const std::shared_ptr<const void>& doc)
{
    std::vector<JsonTableCol> r;
    for (uint64_t i = 0; i < cs.size(); i++) {
        const l2::Map c = l2::at(cs, i);
        JsonTableCol col;
        col.kind = JsonTableCol::K(l2::num<uint8_t>(c, 1, 0));
        col.name = std::string(l2::str(c, 2));
        col.pos = l2::num<uint32_t>(c, l2::Pos, 0);
        if (l2::has(c, 3)) {
            col.call = ExprH::l2(doc, ExprRef::of_l2(l2::child(c, 3)));   // B2c4d: its holes ExprRef's null operands
        }
        col.path = std::string(l2::str(c, 4));
        col.path_pos = l2::num<uint32_t>(c, 43, 0);
        if (l2::has(c, 5)) col.cols = json_table_cols_of_l2(l2::seq(c, 5), doc);
        r.push_back(std::move(col));
    }
    return r;
}

inline std::shared_ptr<JsonTable> RangeRef::jtable(const std::shared_ptr<const void>& doc) const
{
    if (code() != l2::code::JsonTableRange) return nullptr;
    auto jt = std::make_shared<JsonTable>();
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
