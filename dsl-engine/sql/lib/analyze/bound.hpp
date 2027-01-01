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

// The binder's scalars and relations (docs/sql-l4-design.md, S3 and S4): what lib/analyze
// binds a query to, by the functions S1 and S2 gave them. They are L4's nodes in the
// binder's document.
//
//   SExpr, RExpr    handles: a scalar, a relation (null: none)
//   SNode, RNode    what they point to (the handles themselves)
//   SAgg, SWin, SSrf, SUnit    an aggregate, a window function, a set-returning function, a
//                   FROM's unit over them
//   compile(x)      the row engine's (exec/compile.hpp): BExprP of a scalar, PlanP of a
//                   relation, lowered, its unplanned joins planned. What evaluates, or
//                   outlives the binder, is compiled. A node compiled is not changed after.
//   node_id(x)      a node's identity, while its binder lives
//
// A tiny map does not move when it grows a field (its capacity is fixed), so a node's address
// is its identity, and a field set is seen through every handle.
//
// A write to a document fails only without memory: like the row engine's operator new, it
// ends the process.

#pragma once

#include "../core/core.hpp"
#include "row_env.hpp"

#include <concepts>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace memoria::sql {

namespace l4ir = ::memoria::sql::ir::l4;

struct BExpr;
class BindDoc;
class RExpr;
class SList;

using ColMarks = std::shared_ptr<std::vector<uint8_t>>;

// The document of the binder that runs on this thread (BindScope); the makers' (mk, call, ...).
extern thread_local BindDoc* bind_doc;

// The bit of a scalar's key that says it equals no other (own_key): the rest is its number in
// its document.
inline constexpr uint64_t OwnKey = uint64_t(1) << 63;

// A scalar; `*e` and `e->` are the handle itself.
class SExpr {
public:
    SExpr() noexcept = default;
    SExpr(std::nullptr_t) noexcept {}
    SExpr(BindDoc* d, logos::writ::TinyObjectMap* n) noexcept: d_(d), n_(n) {}

    explicit operator bool() const noexcept { return n_ != nullptr; }
    SExpr* operator->() const noexcept { return const_cast<SExpr*>(this); }
    SExpr& operator*() const noexcept { return const_cast<SExpr&>(*this); }
    friend bool operator==(const SExpr& a, std::nullptr_t) noexcept { return !a.n_; }
    friend bool operator==(const SExpr& a, const SExpr& b) noexcept { return a.n_ == b.n_; }

    BindDoc* doc() const noexcept { return d_; }
    logos::writ::TinyObjectMap* raw() const noexcept { return n_; }
    l4ir::Scalar::Ref ref() const noexcept;

    BK get_kind() const noexcept;
    SqlType get_type() const noexcept;
    Value get_val() const noexcept;
    int get_index() const noexcept;
    Fn get_fn() const noexcept;
    DlFn get_dl() const noexcept;
    bool get_negated() const noexcept;
    bool get_flag() const noexcept;
    uint8_t get_coll_how() const noexcept { return uint8_t(coll_bits()); }
    bool get_coll_set() const noexcept { return (coll_bits() >> 8) & 1; }
    uint16_t get_coll() const noexcept { return uint16_t(coll_bits() >> 16); }
    uint16_t get_coll_a() const noexcept { return uint16_t(coll_bits() >> 32); }
    uint16_t get_coll_b() const noexcept { return uint16_t(coll_bits() >> 48); }
    uint32_t get_coll_pos() const noexcept { return uint32_t(cpos_bits()); }
    uint32_t get_coll_pos2() const noexcept { return uint32_t(cpos_bits() >> 32); }
    SList get_args() const noexcept;
    SExpr get_else() const noexcept;
    SExpr get_lhs() const noexcept;
    SList get_items() const noexcept;
    RExpr get_sub() const noexcept;
    uint64_t get_key() const noexcept;   // 0: none (scalar_ops.hpp)
    std::string_view get_name() const noexcept;
    std::shared_ptr<const JsonExprSpec> get_jspec() const noexcept;
    FunctionP get_ufn() const noexcept;

    void set_type(const SqlType& x) noexcept;
    void set_type_coll(uint16_t x) noexcept;
    void set_val(const Value& x) noexcept;
    void set_index(int x) noexcept;
    void set_fn(Fn x) noexcept;
    void set_dl(DlFn x) noexcept;
    void set_negated(bool x) noexcept;
    void set_flag(bool x) noexcept;
    void set_coll_how(uint8_t x) noexcept { set_coll_bits((coll_bits() & ~uint64_t(0xff)) | x); }
    void set_coll_set(bool x) noexcept { set_coll_bits((coll_bits() & ~uint64_t(0xff00)) | uint64_t(x) << 8); }
    void set_coll(uint16_t x) noexcept { set_coll_bits((coll_bits() & ~(uint64_t(0xffff) << 16)) | uint64_t(x) << 16); }
    void set_coll_ab(uint16_t a, uint16_t b) noexcept
    {
        set_coll_bits((coll_bits() & 0xffffffffu) | uint64_t(a) << 32 | uint64_t(b) << 48);
    }
    void set_coll_pos(uint32_t x) noexcept { set_cpos_bits((cpos_bits() & ~uint64_t(0xffffffffu)) | x); }
    void set_coll_pos2(uint32_t x) noexcept { set_cpos_bits((cpos_bits() & 0xffffffffu) | uint64_t(x) << 32); }
    void set_args(const std::vector<SExpr>& x) noexcept;
    void set_else(const SExpr& x) noexcept;
    void set_lhs(const SExpr& x) noexcept;
    void set_items(const std::vector<SExpr>& x) noexcept;
    void set_sub(const RExpr& x) noexcept;
    void set_key(uint64_t x) noexcept;
    void set_name(std::string_view x) noexcept;
    void set_jspec(std::shared_ptr<const JsonExprSpec> x) noexcept;
    void set_ufn(FunctionP x) noexcept;

private:
    BindDoc* d_{};
    logos::writ::TinyObjectMap* n_{};

    uint64_t coll_bits() const noexcept;
    uint64_t cpos_bits() const noexcept;
    void set_coll_bits(uint64_t x) noexcept;
    void set_cpos_bits(uint64_t x) noexcept;
};
using SNode = SExpr;

// A document's sequence read as `T`s (`Self` reads one by its index), by value.
template <class Self, class T>
class SeqReader {
public:
    class iterator {
    public:
        using iterator_category = std::input_iterator_tag;
        using iterator_concept = std::random_access_iterator_tag;
        using value_type = T;
        using difference_type = std::ptrdiff_t;
        using pointer = void;
        using reference = T;
        iterator() noexcept = default;
        iterator(const Self* s, size_t i) noexcept: s_(s), i_(std::ptrdiff_t(i)) {}
        T operator*() const noexcept { return s_->at(size_t(i_)); }
        T operator[](difference_type n) const noexcept { return s_->at(size_t(i_ + n)); }
        iterator& operator++() noexcept { ++i_; return *this; }
        iterator operator++(int) noexcept { auto t = *this; ++i_; return t; }
        iterator& operator--() noexcept { --i_; return *this; }
        iterator operator--(int) noexcept { auto t = *this; --i_; return t; }
        iterator& operator+=(difference_type n) noexcept { i_ += n; return *this; }
        iterator& operator-=(difference_type n) noexcept { i_ -= n; return *this; }
        friend iterator operator+(iterator a, difference_type n) noexcept { return a += n; }
        friend iterator operator+(difference_type n, iterator a) noexcept { return a += n; }
        friend iterator operator-(iterator a, difference_type n) noexcept { return a -= n; }
        friend difference_type operator-(const iterator& a, const iterator& b) noexcept { return a.i_ - b.i_; }
        friend bool operator==(const iterator& a, const iterator& b) noexcept { return a.i_ == b.i_; }
        friend auto operator<=>(const iterator& a, const iterator& b) noexcept { return a.i_ <=> b.i_; }

    private:
        const Self* s_{};
        std::ptrdiff_t i_{};
    };
    bool empty() const noexcept { return self().size() == 0; }
    T operator[](size_t i) const noexcept { return self().at(i); }
    T back() const noexcept { return self().at(self().size() - 1); }
    iterator begin() const noexcept { return {&self(), 0}; }
    iterator end() const noexcept { return {&self(), self().size()}; }

private:
    const Self& self() const noexcept { return static_cast<const Self&>(*this); }
};

// A scalar's arguments, a relation's expressions.
class SList: public SeqReader<SList, SExpr> {
public:
    SList() noexcept = default;
    SList(BindDoc* d, logos::writ::ArrayRef a) noexcept: d_(d), a_(a), n_(a.size()) {}
    explicit SList(SExpr one) noexcept: d_(one.doc()), one_(one.raw()), n_(1) {}   // a cast's
    size_t size() const noexcept { return n_; }
    SExpr at(size_t i) const noexcept;
    operator std::vector<SExpr>() const { return std::vector<SExpr>(begin(), end()); }

private:
    BindDoc* d_{};
    logos::writ::ArrayRef a_;
    logos::writ::TinyObjectMap* one_{};
    size_t n_{};
};

// A relation's columns' types, and names.
class TypeList: public SeqReader<TypeList, SqlType> {
public:
    TypeList() noexcept = default;
    explicit TypeList(logos::idl::SeqRef<int64_t> s) noexcept: s_(s) {}
    size_t size() const noexcept { return s_.size(); }
    SqlType at(size_t i) const noexcept { return l4::unpack(s_[i]); }
    operator std::vector<SqlType>() const { return std::vector<SqlType>(begin(), end()); }

private:
    logos::idl::SeqRef<int64_t> s_;
};

class NameList: public SeqReader<NameList, std::string_view> {
public:
    NameList() noexcept = default;
    explicit NameList(logos::idl::SeqRef<std::string_view> s) noexcept: s_(s) {}
    size_t size() const noexcept { return s_.size(); }
    std::string_view at(size_t i) const noexcept { return s_[i]; }
    operator std::vector<std::string>() const { return std::vector<std::string>(begin(), end()); }

private:
    logos::idl::SeqRef<std::string_view> s_;
};

// A relation. A block or a join is a `join` node, unplanned: its inputs any number
// (get_inputs), its conjuncts its expressions (get_exprs), an outer join's ON get_pred.
class RExpr {
public:
    RExpr() noexcept = default;
    RExpr(std::nullptr_t) noexcept {}
    RExpr(BindDoc* d, logos::writ::TinyObjectMap* n) noexcept: d_(d), n_(n) {}

    explicit operator bool() const noexcept { return n_ != nullptr; }
    RExpr* operator->() const noexcept { return const_cast<RExpr*>(this); }
    RExpr& operator*() const noexcept { return const_cast<RExpr&>(*this); }
    friend bool operator==(const RExpr& a, std::nullptr_t) noexcept { return !a.n_; }

    BindDoc* doc() const noexcept { return d_; }
    logos::writ::TinyObjectMap* raw() const noexcept { return n_; }
    l4ir::Rel::Ref ref() const noexcept;

    PK get_kind() const noexcept;
    TypeList get_types() const noexcept;
    NameList get_names() const noexcept;
    std::vector<ColumnOrigin> get_origins() const;
    std::vector<bool> get_coll_explicit() const;
    RExpr get_in() const noexcept;
    RExpr get_in2() const noexcept;
    std::vector<RExpr> get_inputs() const;
    ColMarks get_cols_used() const;
    std::vector<std::vector<SExpr>> get_rows() const;
    SExpr get_pred() const noexcept;
    SList get_exprs() const noexcept;
    SList get_exprs2() const noexcept { return {}; }
    JoinKind get_join() const noexcept;
    int get_cte() const noexcept;

    void set_name(size_t i, std::string_view x) noexcept;
    void set_origins(const std::vector<ColumnOrigin>& x) noexcept;
    void set_cols_used(ColMarks x);
    void set_pred(const SExpr& x) noexcept;

private:
    BindDoc* d_{};
    logos::writ::TinyObjectMap* n_{};
};
using RNode = RExpr;

inline const void* node_id(const SExpr& e) noexcept { return e.raw(); }
inline const void* node_id(const RExpr& p) noexcept { return p.raw(); }

// A binder's document: its nodes, their environment, and what is kept beside them until they
// are compiled. Binders nested in one that runs share its document.
class BindDoc: public std::enable_shared_from_this<BindDoc> {
public:
    explicit BindDoc(StoreAccess& st);
    ~BindDoc();
    BindDoc(const BindDoc&) = delete;

    logos::writ::WritCtr& writ() noexcept { return doc_; }
    logos::writ::MemHolder* holder() const noexcept { return doc_.holder(); }
    RowEnv& env() noexcept { return env_; }

    uint32_t value(const Value& v)
    {
        env_.values.push_back(v);
        return uint32_t(env_.values.size() - 1);
    }
    // The number of a node equal to no other (own_key).
    uint64_t next_own() noexcept { return ++own_; }
    // An object's index in its vector of the environment.
    template <class T> uint32_t object(std::vector<T>& v, const T& x)
    {
        auto [it, fresh] = objects_.try_emplace(x.get(), uint32_t(v.size()));
        if (fresh) v.push_back(x);
        return it->second;
    }
    // The columns read of a scan, marked while the query above it binds.
    // (Written to the node when it is compiled.)
    ColMarks marks(const RExpr& p) const;
    void set_marks(const RExpr& p, ColMarks m);

    // An engine's compiled nodes of this document (none: nothing compiled).
    struct Compiled {
        virtual ~Compiled() = default;
        virtual bool has(const void* node) const = 0;
    };
    std::unique_ptr<Compiled> compiled_by;
    bool compiled(const void* node) const { return compiled_by && compiled_by->has(node); }
    // The marks of the scans not compiled yet, written to their nodes (before a compile);
    // those compiled forgotten (after it).
    void write_marks();
    void forget_marks();
    // A document of its own with a deep copy of `r` its Result's body.
    static Expected<logos::writ::WritCtr> copy_of(const RExpr& r);
    // The printer's text (l4::print) of a node of this document.
    std::string text(const RExpr& r) const;
    std::string text(const SExpr& e) const;

private:
    logos::writ::WritCtr doc_;
    RowEnv env_;
    uint64_t own_{};
    std::unordered_map<const void*, uint32_t> objects_;
    std::unordered_map<const void*, std::pair<RExpr, ColMarks>> marks_;
};

// While it lives, the thread's makers write to `d`.
class BindScope {
public:
    explicit BindScope(BindDoc* d) noexcept: saved_(std::exchange(bind_doc, d)) {}
    ~BindScope() { bind_doc = saved_; }
    BindScope(const BindScope&) = delete;

private:
    BindDoc* saved_;
};

class BindDocH {
public:
    BindScope scope(StoreAccess& st)
    {
        if (!doc_) doc_ = bind_doc_shared(st);
        return BindScope(doc_.get());
    }
    BindDoc* get() const noexcept { return doc_.get(); }

private:
    std::shared_ptr<BindDoc> doc_;
    static std::shared_ptr<BindDoc> bind_doc_shared(StoreAccess& st);
};
inline BindScope scope_of(const SExpr& e) noexcept { return BindScope(e.doc()); }

SExpr new_scalar(BK k, const SqlType& t);
SExpr clone(const SExpr& e);

inline const void* node_id(const std::shared_ptr<BExpr>& e) noexcept { return e.get(); }

template <class E> concept ScalarHandle = std::same_as<E, SExpr> || std::same_as<E, std::shared_ptr<BExpr>>;

// Its first `n` arguments replaced by `f` of them (the scalar one's own: a clone), and a
// scalar of `like`'s representation (the row engine's: exec/exec.hpp).
template <class F> void map_args(SExpr& e, size_t n, F f)
{
    if (!n) return;
    std::vector<SExpr> args = e.get_args();
    for (size_t i = 0; i < n; i++) args[i] = f(args[i]);
    e.set_args(args);
}
inline SExpr new_scalar_like(const SExpr& e, BK k, const SqlType& t)
{
    const BindScope in = scope_of(e);
    return new_scalar(k, t);
}

// A LATERAL unit of a block (its relation joined per row of what its frame reads).
inline bool lateral_unit(const RExpr& p) { return p && p->get_kind() == PK::lateral && !p->get_in(); }

// A FROM's unit: the plan of an item (`P`: the row engine's PlanP, or the binder's RExpr).
template <class P> struct UnitT {
    P plan;
    int lo{}, hi{};   // its slots in the FROM's row
};

using SAgg = AggSpecT<SExpr>;
// Those of an aggregation (PK::aggregate).
std::vector<SAgg> aggregates_of(const RExpr& r);
using SWinBound = WinBoundT<SExpr>;
using SWin = WinSpecT<SExpr>;
using SSrf = SrfCallT<SExpr>;
using SUnit = UnitT<RExpr>;

// What the binder asks of the row engine, a module above, which fills it before main()
// (exec/compile.cpp): what PostgreSQL evaluates at parse analysis, and the compiled
// expressions the catalog's partition trees keep.
struct RowEngineOps {
    // The text `s` read as a reg type's value (regclassin and the like).
    Expected<Value> (*reg_in)(StoreAccess& st, TextPool& pool, std::string_view s, TypeId t){};
    // A scalar over no row, evaluated.
    Expected<Value> (*value)(StoreAccess& st, TextPool& pool, const SExpr& e){};
    Expected<std::shared_ptr<BExpr>> (*compile)(const SExpr& e){};
};
extern RowEngineOps row_engine;

}   // namespace memoria::sql
