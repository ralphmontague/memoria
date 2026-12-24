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

namespace l2 {
namespace code {
inline constexpr uint64_t Names = 0x3000000000052ull, SetItem = 0x3000000000053ull, OnConflict = 0x3000000000054ull,
                          Insert = 0x3000000000055ull, Update = 0x3000000000056ull, Delete = 0x3000000000057ull,
                          Merge = 0x3000000000058ull, MergeWhen = 0x3000000000059ull;
}
// An expression at k, borrowed (the statement keeps its document; a maker's writer copies
// it), or none.
inline ExprH held(Map m, uint8_t k) noexcept { return has(m, k) ? operand_of(ExprRef::of_l2(child(m, k)), nullptr) : ExprH(); }
}   // namespace l2

// Places in the text (a column list's, a SET list's): a vector's, or an L2 sequence's.
class Positions {
public:
    Positions() = default;
    explicit Positions(const std::vector<ast::Pos>& v) noexcept: v_(&v) {}
    explicit Positions(logos::writ::ArrayRef a) noexcept: a_(a) {}
    size_t size() const noexcept { return v_ ? v_->size() : size_t(a_.size()); }
    bool empty() const noexcept { return size() == 0; }
    ast::Pos operator[](size_t i) const noexcept
    {
        return v_ ? (*v_)[i] : ast::Pos(logos::idl::Wire<int64_t>::read(a_.get(i), a_.holder()));
    }
    // A place, 0 past the list's end (an item's place when it has one).
    ast::Pos at_or_none(size_t i) const noexcept { return i < size() ? (*this)[i] : ast::Pos{}; }

private:
    const std::vector<ast::Pos>* v_{};
    logos::writ::ArrayRef a_{};
};

// A SET item: a column's name and its value (UPDATE's, ON CONFLICT DO UPDATE's, a WHEN
// clause's).
class SetRef {
public:
    SetRef(const std::pair<std::string, ExprH>& s) noexcept: s_(&s) {}
    static SetRef of_l2(l2::Map m) noexcept { return SetRef(m); }
    void operator&() const = delete("a SetRef is read, not kept");
    TextRef name() const noexcept { return s_ ? TextRef(s_->first) : TextRef(l2::str(m_, 1)); }
    ExprH expr() const noexcept { return s_ ? s_->second : l2::held(m_, 2); }
    // `const auto [name, e] = set`: as the pair it replaced.
    template <size_t I>
    auto get() const noexcept
    {
        if constexpr (I == 0) return name();
        else return expr();
    }

private:
    explicit SetRef(l2::Map m) noexcept: m_(m) {}
    const std::pair<std::string, ExprH>* s_{};
    l2::Map m_{};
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
    using type = memoria::sql::ExprH;
};

namespace memoria::sql {

using Items = RefList<ast::SelectItem, ItemRef>;
using Ctes = RefList<ast::Cte, CteRef>;
using NameLists = RefList<std::vector<std::string>, NameRefs>;

class ConflictRef {
public:
    ConflictRef() = default;
    ConflictRef(const ast::OnConflict* c) noexcept: c_(c) {}
    static ConflictRef of_l2(l2::Map m) noexcept { return ConflictRef(m); }
    explicit operator bool() const noexcept { return c_ != nullptr || !m_.is_null(); }
    void operator&() const = delete("a ConflictRef is read, not kept");
    NameRefs cols() const noexcept { return c_ ? NameRefs(c_->cols) : NameRefs(l2::seq(m_, 1)); }
    // A key's expression (its `cols` entry empty) or none.
    Exprs exprs() const noexcept { return c_ ? Exprs(c_->exprs) : Exprs(std::initializer_list<l2::Map>{}, l2::seq(m_, 2), l2::seq(m_, 8)); }
    ExprH index_where() const noexcept { return c_ ? c_->index_where : l2::held(m_, 3); }
    TextRef constraint() const noexcept { return c_ ? TextRef(c_->constraint) : TextRef(l2::str(m_, 4)); }
    bool update() const noexcept { return c_ ? c_->update : l2::has(m_, 5); }
    SetRefs sets() const noexcept { return c_ ? SetRefs(c_->sets) : SetRefs(l2::seq(m_, 6)); }
    ExprH where() const noexcept { return c_ ? c_->where : l2::held(m_, 7); }
    // Whether it names its arbiter (a column list, a constraint) or updates.
    bool infers() const noexcept { return update() || !cols().empty() || !constraint().empty(); }

private:
    explicit ConflictRef(l2::Map m) noexcept: m_(m) {}
    const ast::OnConflict* c_{};
    l2::Map m_{};
};

class WhenRef {
public:
    WhenRef(const ast::MergeWhen& w) noexcept: w_(&w) {}
    static WhenRef of_l2(l2::Map m) noexcept { return WhenRef(m); }
    void operator&() const = delete("a WhenRef's identity is id(), not its address");
    char match() const noexcept { return w_ ? w_->match : char(l2::num<uint8_t>(m_, 1, 0)); }
    ExprH cond() const noexcept { return w_ ? w_->cond : l2::held(m_, 2); }
    char action() const noexcept { return w_ ? w_->action : char(l2::num<uint8_t>(m_, 3, 0)); }
    SetRefs sets() const noexcept { return w_ ? SetRefs(w_->sets) : SetRefs(l2::seq(m_, 4)); }
    Positions set_pos() const noexcept { return w_ ? Positions(w_->set_pos) : Positions(l2::seq(m_, 5)); }
    NameRefs cols() const noexcept { return w_ ? NameRefs(w_->cols) : NameRefs(l2::seq(m_, 6)); }
    Positions col_pos() const noexcept { return w_ ? Positions(w_->col_pos) : Positions(l2::seq(m_, 7)); }
    Exprs values() const noexcept { return w_ ? Exprs(w_->values) : Exprs(std::initializer_list<l2::Map>{}, l2::seq(m_, 8)); }
    bool default_values() const noexcept { return w_ ? w_->default_values : l2::has(m_, 9); }
    char overriding() const noexcept { return w_ ? w_->overriding : char(l2::num<uint8_t>(m_, 10, 0)); }
    ast::Pos pos() const noexcept { return w_ ? w_->pos : l2::num<uint32_t>(m_, l2::Pos, 0); }
    const void* id() const noexcept { return w_ ? static_cast<const void*>(w_) : static_cast<const void*>(m_.ptr()); }

private:
    explicit WhenRef(l2::Map m) noexcept: m_(m) {}
    const ast::MergeWhen* w_{};
    l2::Map m_{};
};
using Whens = RefList<ast::MergeWhen, WhenRef>;

// B4b: an AST statement, or an L2 one (lib/ir/l3.logos's Insert, Update, Delete, Merge:
// one numbering of their keys).
class DmlRef {
public:
    DmlRef() = default;
    // implicit: a statement's, its L2 item (B6b: every DML statement has one; the parse's
    // seal and the makers' writers make it)
    DmlRef(const ast::Stmt& s) noexcept: m_(s.item.m)
    {
        assert((s.item || !(s.kind == ast::SK::insert || s.kind == ast::SK::update || s.kind == ast::SK::delete_ || s.kind == ast::SK::merge))
               && "a DML statement without its item: a draft's reading takes the draft");
    }
    // implicit: a draft's (B6b: a maker's statement before it is written, the writer's input)
    DmlRef(const ast::Draft& s) noexcept
    {
        if (s.item) m_ = s.item.m;
        else s_ = &s;
    }
    static DmlRef of_l2(l2::Map m) noexcept
    {
        DmlRef r;
        r.m_ = m;
        return r;
    }
    explicit operator bool() const noexcept { return s_ != nullptr || !m_.is_null(); }
    void operator&() const = delete("a DmlRef is read, not kept: hold the statement");
    bool is_l2() const noexcept { return !s_ && !m_.is_null(); }
    l2::Map l2_map() const noexcept { return m_; }
    ast::SK kind() const noexcept
    {
        if (s_) [[likely]] return s_->kind;
        switch (m_.schema_type_code()) {
            case l2::code::Insert: return ast::SK::insert;
            case l2::code::Update: return ast::SK::update;
            case l2::code::Delete: return ast::SK::delete_;
            default: return ast::SK::merge;
        }
    }
    ast::Pos pos() const noexcept { return s_ ? s_->pos : l2::num<uint32_t>(m_, l2::Pos, 0); }
    // The target: its schema (empty: by the search path), name, place, alias.
    // (B4d: in the statement's item, keys 3 and 20-23.)
    TextRef schema() const noexcept { return s_ ? TextRef(s_->schema) : TextRef(l2::str(m_, 20)); }
    TextRef name() const noexcept { return s_ ? TextRef(s_->name) : TextRef(l2::str(m_, 3)); }
    ast::Pos name_pos() const noexcept { return s_ ? s_->name_pos : l2::num<uint32_t>(m_, 23, 0); }
    TextRef alias() const noexcept { return s_ ? TextRef(s_->alias) : TextRef(l2::str(m_, 21)); }
    bool only() const noexcept { return s_ ? s_->only : l2::has(m_, 22); }
    // INSERT's columns: their names, places, field paths (t(c.f)), subscripts (t(a[i])).
    NameRefs cols() const noexcept { return s_ ? NameRefs(s_->cols) : NameRefs(l2::seq(m_, 4)); }
    Positions col_pos() const noexcept { return s_ ? Positions(s_->col_pos) : Positions(l2::seq(m_, 5)); }
    NameLists col_fields() const noexcept { return s_ ? NameLists(s_->col_fields) : NameLists(l2::seq(m_, 6)); }
    ExprRows col_subs() const noexcept { return s_ ? ExprRows(s_->col_subs) : ExprRows(l2::seq(m_, 7)); }
    // INSERT's source.
    QueryRef query() const noexcept
    {
        if (s_) [[likely]] return s_->query ? *s_->query : QueryRef();
        return l2::has(m_, 9) ? QueryRef::of_l2(l2::child(m_, 9)) : QueryRef();
    }
    char overriding() const noexcept { return s_ ? s_->overriding : char(l2::num<uint8_t>(m_, 8, 0)); }
    // UPDATE's SET items and their names' places.
    SetRefs sets() const noexcept { return s_ ? SetRefs(s_->sets) : SetRefs(l2::seq(m_, 14)); }
    Positions set_pos() const noexcept { return s_ ? Positions(s_->set_pos) : Positions(l2::seq(m_, 15)); }
    // UPDATE's FROM, DELETE's USING; MERGE's USING.
    Ranges from() const noexcept { return s_ ? Ranges(s_->from) : Ranges(l2::seq(m_, 16)); }
    // WHERE; MERGE's ON.
    ExprH where() const noexcept { return s_ ? s_->where : l2::held(m_, 17); }
    ConflictRef on_conflict() const noexcept
    {
        if (s_) [[likely]] return ConflictRef(s_->on_conflict.get());
        return l2::has(m_, 10) ? ConflictRef::of_l2(l2::child(m_, 10)) : ConflictRef();
    }
    Items returning() const noexcept { return s_ ? Items(s_->returning) : Items(l2::seq(m_, 11)); }
    Whens merge_whens() const noexcept { return s_ ? Whens(s_->merge_whens) : Whens(l2::seq(m_, 18)); }
    Ctes with() const noexcept { return s_ ? Ctes(s_->with) : Ctes(l2::seq(m_, 1)); }
    bool with_recursive() const noexcept { return s_ ? s_->with_recursive : l2::has(m_, 2); }
    // A MERGE's pass (run_merge's statements): an UPDATE's or DELETE's rows' policies are
    // errors; an INSERT's query's last `merge_pass` columns its source's, read by
    // RETURNING as `merge_pass_qual`.
    bool merge_action() const noexcept { return s_ ? s_->merge_action : l2::has(m_, 19); }
    size_t merge_pass() const noexcept { return s_ ? s_->merge_pass : size_t(l2::num<uint32_t>(m_, 12, 0)); }
    TextRef merge_pass_qual() const noexcept { return s_ ? TextRef(s_->merge_pass_qual) : TextRef(l2::str(m_, 13)); }

private:

    const ast::Draft* s_{};
    l2::Map m_{};
};

// B4b: a data-modifying WITH query's statement (a DML statement's WITH): the AST's, or an
// L2 one's; none for a query.
inline DmlRef CteRef::stmt() const noexcept
{
    if (c_) [[likely]] return c_->dml ? DmlRef(*c_->dml) : DmlRef();
    return l2::has(m_, 5) ? DmlRef::of_l2(l2::child(m_, 5)) : DmlRef();
}

// ---- M4 B4c: the writer's input a DML statement's reading makes (the makers': a
// statement copied or rewritten), as query_ast is of a query: its parts made AST, its
// expressions the handles they are (an L2 node's over `doc`; none: borrowed, the statement
// keeps its document); an AST statement's queries, ranges and WITH statements aliased,
// owning nothing.
inline std::shared_ptr<ast::Draft> dml_value(DmlRef s, const std::shared_ptr<const void>& doc = nullptr);

// M4 B4e: a COPY option as written, PostgreSQL's DefElem (lib/ir/l3.logos's CopyOption):
// its name lower-cased (the old syntax's as gram.y names it: format, delimiter,
// force_quote, ...), its argument's kind, its value (a word lower-cased, a string, a
// number's text), its list (a column list, a parenthesized list's words), its place.
enum class CopyArg: uint8_t { none, word, string, number, star, list };

class CopyOptRef {
public:
    explicit CopyOptRef(l2::Map m) noexcept: m_(m) {}
    void operator&() const = delete("a CopyOptRef is read, not kept");
    TextRef name() const noexcept { return l2::str(m_, 1); }
    CopyArg arg() const noexcept { return CopyArg(l2::num<uint8_t>(m_, 2, 0)); }
    TextRef value() const noexcept { return l2::str(m_, 3); }
    NameRefs list() const noexcept { return NameRefs(l2::seq(m_, 4)); }
    ast::Pos pos() const noexcept { return l2::num<uint32_t>(m_, 40, 0); }

private:
    l2::Map m_;
};

class CopyOpts {
public:
    class iterator {
    public:
        using value_type = CopyOptRef;
        using difference_type = std::ptrdiff_t;
        iterator() = default;
        iterator(logos::writ::ArrayRef a, size_t i) noexcept: a_(a), i_(i) {}
        CopyOptRef operator*() const noexcept { return CopyOptRef(l2::at(a_, i_)); }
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
    explicit CopyOpts(logos::writ::ArrayRef a) noexcept: a_(a) {}
    size_t size() const noexcept { return size_t(a_.size()); }
    bool empty() const noexcept { return size() == 0; }
    CopyOptRef operator[](size_t i) const noexcept { return CopyOptRef(l2::at(a_, i)); }
    iterator begin() const noexcept { return iterator(a_, 0); }
    iterator end() const noexcept { return iterator(a_, size()); }

private:
    logos::writ::ArrayRef a_{};
};

namespace l2::code {
inline constexpr uint64_t Statement = 0x300000000007Cull;
}

// M4 B6d: a statement's statements, its item's (lib/ir/l3.logos's Statement at key 41):
// ALTER TABLE's and ALTER TYPE's actions after the first, CREATE SCHEMA's elements, BEGIN
// ATOMIC's statements; PREPARE's, COPY's, ALTER ROLE / DATABASE ... SET's and ALTER
// DEFAULT PRIVILEGES' statement (inner_of). Each made at the call, its item of the
// statement's document (kept with it).
inline std::vector<std::shared_ptr<ast::Stmt>> statements_of(const ast::Stmt& s)
{
    std::vector<std::shared_ptr<ast::Stmt>> r;
    if (!s.item || !l2::has(s.item.m, 41)) return r;
    const logos::writ::ArrayRef xs = l2::seq(s.item.m, 41);
    r.reserve(xs.size());
    for (uint64_t i = 0; i < xs.size(); i++) {
        const l2::Map x = l2::at(xs, i);
        auto st = std::make_shared<ast::Stmt>();
        st->kind = ast::SK(l2::num<uint8_t>(x, 1, 0));
        st->text = std::string(l2::str(x, 2));
        st->pos = l2::num<uint32_t>(x, l2::Pos, 0);
        if (l2::has(x, 3)) st->item = StmtH{l2::child(x, 3), s.item.doc};
        r.push_back(std::move(st));
    }
    return r;
}
inline std::shared_ptr<ast::Stmt> inner_of(const ast::Stmt& s)
{
    auto xs = statements_of(s);
    return xs.empty() ? nullptr : std::move(xs.front());
}

// M4 B4e: a COPY statement's reading: its L2 item (lib/ir/l3.logos's Copy), the parse's
// always. Its statement (COPY (query) TO) is the item's (inner_of, B6d).
class CopyRef {
public:
    CopyRef(const ast::Stmt& s) noexcept: m_(s.item.m) {}
    void operator&() const = delete("a CopyRef is read, not kept");
    // FROM (else TO), PROGRAM, STDIN / STDOUT (else the file, or the program).
    bool from() const noexcept { return l2::has(m_, 26); }
    bool program() const noexcept { return l2::has(m_, 27); }
    bool stdio() const noexcept { return l2::has(m_, 28); }
    TextRef file() const noexcept { return l2::str(m_, 29); }
    // gram.y's "STDIN/STDOUT not allowed with PROGRAM" place (@5, @8): none for the table form.
    std::optional<ast::Pos> program_stdio_pos() const noexcept
    {
        if (!l2::has(m_, 30)) return std::nullopt;
        return ast::Pos(l2::num<uint32_t>(m_, 30, 0));
    }
    // The table form: its relation (empty for the statement's form), columns, WHERE.
    TextRef schema() const noexcept { return l2::str(m_, 20); }
    TextRef name() const noexcept { return l2::str(m_, 3); }
    NameRefs cols() const noexcept { return NameRefs(l2::seq(m_, 4)); }
    ExprH where() const noexcept { return l2::held(m_, 17); }
    ast::Pos where_pos() const noexcept { return l2::num<uint32_t>(m_, 25, 0); }
    CopyOpts opts() const noexcept { return CopyOpts(l2::seq(m_, 31)); }

private:
    l2::Map m_;
};

// B4d: the statement of an L2 DML item of `doc` (a data-modifying WITH query's); an AST
// one's writer's input.
inline std::shared_ptr<ast::Stmt> dml_stmt(DmlRef d, std::shared_ptr<const void> doc)
{
    if (!d.is_l2()) return dml_value(d);
    auto r = std::make_shared<ast::Stmt>();
    r->kind = d.kind();
    r->pos = d.pos();
    r->item = StmtH{d.l2_map(), std::move(doc)};
    return r;
}

// A WITH list's readings, as the binder keeps them (Binder::StmtCtes).
inline std::vector<CteRef> ctes_of(Ctes cs)
{
    std::vector<CteRef> r;
    r.reserve(cs.size());
    for (const CteRef c: cs) r.push_back(c);
    return r;
}

inline ast::SelectItem item_value(ItemRef it, const std::shared_ptr<const void>& doc = nullptr)
{
    return ast::SelectItem{operand_of(it.expr(), doc), it.alias(), it.star(), it.star_qual(), it.pos()};
}

inline std::vector<ast::Pos> positions_value(Positions ps)
{
    std::vector<ast::Pos> r(ps.size());
    for (size_t i = 0; i < ps.size(); i++) r[i] = ps[i];
    return r;
}

inline std::vector<std::pair<std::string, ExprH>> sets_value(SetRefs xs, const std::shared_ptr<const void>& doc = nullptr)
{
    std::vector<std::pair<std::string, ExprH>> r;
    r.reserve(xs.size());
    for (const SetRef x: xs) {
        ExprH e = x.expr();
        if (e && !e.doc() && doc) e = operand_of(e.ref(), doc);
        r.emplace_back(std::string(x.name()), std::move(e));
    }
    return r;
}

inline std::shared_ptr<ast::OnConflict> conflict_value(ConflictRef c, const std::shared_ptr<const void>& doc = nullptr)
{
    if (!c) return nullptr;
    auto r = std::make_shared<ast::OnConflict>();
    r->cols = c.cols().strings();
    r->exprs = exprs_ast(c.exprs(), doc);
    r->index_where = c.index_where();
    r->constraint = c.constraint();
    r->update = c.update();
    r->sets = sets_value(c.sets(), doc);
    r->where = c.where();
    return r;
}

inline ast::MergeWhen when_value(WhenRef w, const std::shared_ptr<const void>& doc = nullptr)
{
    ast::MergeWhen r;
    r.match = w.match();
    r.cond = w.cond();
    r.action = w.action();
    r.sets = sets_value(w.sets(), doc);
    r.set_pos = positions_value(w.set_pos());
    r.cols = w.cols().strings();
    r.col_pos = positions_value(w.col_pos());
    r.values = exprs_ast(w.values(), doc);
    r.default_values = w.default_values();
    r.overriding = w.overriding();
    r.pos = w.pos();
    return r;
}

inline ast::Cte cte_value(CteRef c, const std::shared_ptr<const void>& doc = nullptr)
{
    ast::Cte r;
    r.name = c.name();
    r.cols = c.cols().strings();
    if (c.query()) r.query = query_ast(c.query(), doc);
    if (c.dml()) r.dml = c.dml();
    else if (const DmlRef d = c.stmt()) r.dml = dml_value(d, doc);
    r.modifies = c.modifies() && !r.dml;
    r.pos = c.pos();
    return r;
}

inline std::shared_ptr<ast::Draft> dml_value(DmlRef s, const std::shared_ptr<const void>& doc)
{
    auto r = std::make_shared<ast::Draft>();
    r->kind = s.kind();
    r->pos = s.pos();
    r->schema = s.schema();
    r->name = s.name();
    r->name_pos = s.name_pos();
    r->alias = s.alias();
    r->only = s.only();
    r->cols = s.cols().strings();
    r->col_pos = positions_value(s.col_pos());
    for (const NameRefs f: s.col_fields()) r->col_fields.push_back(f.strings());
    for (const Exprs sub: s.col_subs()) r->col_subs.push_back(exprs_ast(sub, doc));
    if (s.query()) r->query = query_ast(s.query(), doc);
    r->overriding = s.overriding();
    r->sets = sets_value(s.sets(), doc);
    r->set_pos = positions_value(s.set_pos());
    for (const RangeRef t: s.from()) r->from.push_back(range_ast(t, doc));
    r->where = s.where();
    r->on_conflict = conflict_value(s.on_conflict(), doc);
    for (const ItemRef it: s.returning()) r->returning.push_back(item_value(it, doc));
    for (const WhenRef w: s.merge_whens()) r->merge_whens.push_back(when_value(w, doc));
    for (const CteRef c: s.with()) r->with.push_back(cte_value(c, doc));
    r->with_recursive = s.with_recursive();
    r->merge_action = s.merge_action();
    r->merge_pass = s.merge_pass();
    r->merge_pass_qual = s.merge_pass_qual();
    return r;
}

}   // namespace memoria::sql
