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


// bound.hpp: the binder's nodes read and written in its document.


#include "bound.hpp"
#include "internal.hpp"

#include <logos/writ/pooled.hpp>

#include <algorithm>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <ranges>

namespace memoria::sql {

thread_local BindDoc* bind_doc = nullptr;

namespace {

namespace lw = logos::writ;
using logos::idl::Seq;

[[noreturn]] void failed(const char* what)
{
    std::fprintf(stderr, "memoria: the binder's document: %s\n", what);
    std::abort();
}

void must(const logos::expected<void>& r)
{
    if (!r) [[unlikely]] failed("a write failed");
}
template <class T> T must(logos::expected<T> r)
{
    if (!r) [[unlikely]] failed("a write failed");
    return std::move(*r);
}

lw::TinyMapRef map_ref(const BindDoc* d, lw::TinyObjectMap* n) noexcept { return lw::TinyMapRef(n, d->holder()); }
lw::TinyMapView map_view(const BindDoc* d, lw::TinyObjectMap* n) noexcept { return lw::TinyMapView(n, d->holder()); }

// `x` read, or written, as the schema `V`. The fields every scalar has (ty, func, index, neg,
// flag, coll, cpos, key, name) have the same keys in each: read as a Call's; the fields every
// relation has (types, names, origins, cexp, used), as a Values'.
template <class V, class X> typename V::Ref as(const X& x) noexcept { return typename V::Ref{map_ref(x.doc(), x.raw())}; }
template <class V, class X> V own(const X& x) noexcept
{
    assert(!x.doc()->compiled(x.raw()) && "a node changed after it is compiled");
    return V{map_view(x.doc(), x.raw())};
}
using AnyScalar = l4ir::Call;
using AnyRel = l4ir::Values;

template <class K> K code_of(lw::TinyObjectMap* n) noexcept { return K(n->schema_type_code()); }
using SK4 = l4ir::Scalar::Kind;
using RK4 = l4ir::Rel::Kind;

lw::TinyObjectMap* raw_of(const lw::TinyMapRef& m) noexcept
{
    return static_cast<lw::TinyObjectMap*>(const_cast<void*>(static_cast<const void*>(m.ptr())));
}

SExpr handle(BindDoc* d, const l4ir::Scalar::Ref& s) noexcept { return SExpr(d, raw_of(s.idl_map())); }
RExpr handle(BindDoc* d, const l4ir::Rel::Ref& r) noexcept { return RExpr(d, raw_of(r.idl_map())); }
SExpr handle(BindDoc* d, const std::optional<l4ir::Scalar::Ref>& s) noexcept { return s ? handle(d, *s) : SExpr(); }
RExpr handle(BindDoc* d, const std::optional<l4ir::Rel::Ref>& r) noexcept { return r ? handle(d, *r) : RExpr(); }
SList list_of(BindDoc* d, const logos::idl::SeqRef<l4ir::Scalar>& s) noexcept { return SList(d, s.array()); }
SList list_of(BindDoc* d, const std::optional<logos::idl::SeqRef<l4ir::Scalar>>& s) noexcept { return s ? SList(d, s->array()) : SList(); }

l4ir::Scalar typed(const SExpr& e)
{
    if (e.doc() != bind_doc && bind_doc) [[unlikely]] failed("a scalar of another document");
    return l4ir::Scalar::idl_read(map_view(e.doc(), e.raw()));
}
l4ir::Rel typed(const RExpr& p)
{
    if (p.doc() != bind_doc && bind_doc) [[unlikely]] failed("a relation of another document");
    return l4ir::Rel::idl_read(map_view(p.doc(), p.raw()));
}

Seq<l4ir::Scalar> seq(BindDoc* d, const std::vector<SExpr>& xs)
{
    auto s = must(Seq<l4ir::Scalar>::make(d->writ(), std::max<size_t>(xs.size(), 1)));
    for (const auto& x: xs) {
        if (!x) [[unlikely]] failed("a null expression in a list");
        must(s.push_back(typed(x)));
    }
    return s;
}
std::optional<Seq<l4ir::Scalar>> opt_seq(BindDoc* d, const std::vector<SExpr>& xs)
{
    if (xs.empty()) return std::nullopt;
    return seq(d, xs);
}
std::optional<l4ir::Scalar> opt(const SExpr& x)
{
    if (!x) return std::nullopt;
    return typed(x);
}

template <class T> std::optional<T> nonzero(T v) noexcept { return v != T{} ? std::optional<T>(v) : std::nullopt; }
std::optional<uint8_t> flag(bool b) noexcept { return b ? std::optional<uint8_t>(1) : std::nullopt; }

struct Bytes {
    std::vector<uint8_t> v;
    explicit Bytes(const std::vector<bool>& b): v(b.begin(), b.end()) {}
    std::optional<std::span<const uint8_t>> opt() const
    {
        if (v.empty()) return std::nullopt;
        return std::span<const uint8_t>(v);
    }
};

}   // namespace

// ---- scalars

l4ir::Scalar::Ref SExpr::ref() const noexcept { return l4ir::Scalar::Ref::idl_read(map_ref(d_, n_)); }

BK SExpr::get_kind() const noexcept
{
    switch (code_of<SK4>(n_)) {
        case SK4::Col: return BK::column;
        case SK4::Outer: return BK::outer;
        case SK4::Lit: return BK::constant;
        case SK4::Param: return BK::param;
        case SK4::Call: return as<l4ir::Call>(*this).dl() ? BK::dl : BK::call;
        case SK4::Case: return BK::case_;
        case SK4::Cast: return BK::cast;
        case SK4::Test: {
            static constexpr BK kinds[] = {BK::is_null, BK::is_null, BK::is_bool, BK::is_distinct, BK::in_list, BK::like, BK::any_array};
            return kinds[as<l4ir::Test>(*this).op()];
        }
        case SK4::Sub: {
            static constexpr BK kinds[] = {BK::exists, BK::exists, BK::scalar_sub, BK::in_sub, BK::array_sub};
            return kinds[as<l4ir::Sub>(*this).op()];
        }
        case SK4::Slot: {
            static constexpr BK kinds[] = {BK::agg, BK::agg, BK::window, BK::srf};
            return kinds[as<l4ir::Slot>(*this).of()];
        }
        case SK4::JsonExpr: return BK::json_expr;
    }
    failed("a scalar of no kind");
}

SqlType SExpr::get_type() const noexcept { return l4::unpack(as<AnyScalar>(*this).ty()); }

Value SExpr::get_val() const noexcept
{
    if (code_of<SK4>(n_) == SK4::Lit) return d_->env().values[as<l4ir::Lit>(*this).v()];
    if (code_of<SK4>(n_) == SK4::Call) {
        if (auto v = as<l4ir::Call>(*this).v()) return d_->env().values[*v];
    }
    return Value{};
}

int SExpr::get_index() const noexcept
{
    switch (code_of<SK4>(n_)) {
        case SK4::Col: return int(as<l4ir::Col>(*this).i());
        case SK4::Outer: return int(as<l4ir::Outer>(*this).i());
        case SK4::Param: return int(as<l4ir::Param>(*this).n());
        default: return as<AnyScalar>(*this).index().value_or(0);
    }
}

Fn SExpr::get_fn() const noexcept { return Fn(as<AnyScalar>(*this).func().value_or(0)); }
DlFn SExpr::get_dl() const noexcept { return DlFn(as<l4ir::Call>(*this).dl().value_or(0)); }
bool SExpr::get_negated() const noexcept { return as<AnyScalar>(*this).neg().value_or(0); }
bool SExpr::get_flag() const noexcept { return as<AnyScalar>(*this).flag().value_or(0); }
uint64_t SExpr::coll_bits() const noexcept { return as<AnyScalar>(*this).coll().value_or(0); }
uint64_t SExpr::cpos_bits() const noexcept { return as<AnyScalar>(*this).cpos().value_or(0); }
uint64_t SExpr::get_key() const noexcept { return as<AnyScalar>(*this).key().value_or(0); }
std::string_view SExpr::get_name() const noexcept { return as<AnyScalar>(*this).name().value_or(std::string_view{}); }

SList SExpr::get_args() const noexcept
{
    switch (code_of<SK4>(n_)) {
        case SK4::Call: return list_of(d_, as<l4ir::Call>(*this).args());
        case SK4::Case: return list_of(d_, as<l4ir::Case>(*this).args());
        case SK4::Cast: {
            const auto a = as<l4ir::Cast>(*this).arg();
            return a ? SList(handle(d_, a)) : SList();
        }
        case SK4::Test: return list_of(d_, as<l4ir::Test>(*this).args());
        case SK4::Sub: return list_of(d_, as<l4ir::Sub>(*this).corr());
        case SK4::JsonExpr: return list_of(d_, as<l4ir::JsonExpr>(*this).args());
        default: return {};
    }
}

SExpr SExpr::get_else() const noexcept
{
    if (code_of<SK4>(n_) == SK4::Case) return handle(d_, as<l4ir::Case>(*this).otherwise());
    if (code_of<SK4>(n_) == SK4::JsonExpr) return handle(d_, as<l4ir::JsonExpr>(*this).otherwise());
    return {};
}

SExpr SExpr::get_lhs() const noexcept
{
    if (code_of<SK4>(n_) == SK4::Sub) return handle(d_, as<l4ir::Sub>(*this).lhs());
    if (code_of<SK4>(n_) == SK4::JsonExpr) return handle(d_, as<l4ir::JsonExpr>(*this).lhs());
    return {};
}

SList SExpr::get_items() const noexcept
{
    if (code_of<SK4>(n_) == SK4::Call) return list_of(d_, as<l4ir::Call>(*this).items());
    if (code_of<SK4>(n_) == SK4::Sub) return list_of(d_, as<l4ir::Sub>(*this).items());
    return {};
}

RExpr SExpr::get_sub() const noexcept
{
    if (code_of<SK4>(n_) != SK4::Sub) return {};
    const auto r = as<l4ir::Sub>(*this).rel();
    return r ? handle(d_, r) : RExpr();
}

std::shared_ptr<const JsonExprSpec> SExpr::get_jspec() const noexcept
{
    if (code_of<SK4>(n_) != SK4::JsonExpr) return nullptr;
    return d_->env().jspecs[as<l4ir::JsonExpr>(*this).spec()];
}

FunctionP SExpr::get_ufn() const noexcept
{
    if (code_of<SK4>(n_) != SK4::Call) return nullptr;
    const auto u = as<l4ir::Call>(*this).ufn();
    return u ? d_->env().functions[*u] : nullptr;
}

void SExpr::set_type(const SqlType& x) noexcept { must(own<AnyScalar>(*this).set_ty(l4::pack(x))); }

void SExpr::set_type_coll(uint16_t x) noexcept
{
    SqlType t = get_type();
    t.coll = x;
    set_type(t);
}

void SExpr::set_val(const Value& x) noexcept
{
    // A value of its own: the one it had may be another node's too (clone).
    if (code_of<SK4>(n_) == SK4::Lit) must(own<l4ir::Lit>(*this).set_v(d_->value(x)));
    else if (code_of<SK4>(n_) == SK4::Call) must(own<l4ir::Call>(*this).set_v(d_->value(x)));
    else failed("a value of a scalar without one");
}

void SExpr::set_index(int x) noexcept
{
    const SK4 k = code_of<SK4>(n_);
    if ((k == SK4::Col || k == SK4::Outer || k == SK4::Param) && x < 0) failed("a negative slot");
    if (k == SK4::Col) must(own<l4ir::Col>(*this).set_i(uint32_t(x)));
    else if (k == SK4::Outer) must(own<l4ir::Outer>(*this).set_i(uint32_t(x)));
    else if (k == SK4::Param) must(own<l4ir::Param>(*this).set_n(uint32_t(x)));
    else if (k == SK4::Slot) must(own<l4ir::Slot>(*this).set_index(int32_t(x)));
    else must(own<AnyScalar>(*this).set_index(nonzero(int32_t(x))));
}

void SExpr::set_fn(Fn x) noexcept
{
    must(own<AnyScalar>(*this).set_func(nonzero(uint32_t(x))));
    if (code_of<SK4>(n_) == SK4::Call) must(own<l4ir::Call>(*this).set_scoped(flag(x == Fn::domain_check)));
}
void SExpr::set_dl(DlFn x) noexcept { must(own<l4ir::Call>(*this).set_dl(uint8_t(x))); }
void SExpr::set_negated(bool x) noexcept { must(own<AnyScalar>(*this).set_neg(flag(x))); }
void SExpr::set_flag(bool x) noexcept { must(own<AnyScalar>(*this).set_flag(flag(x))); }
void SExpr::set_coll_bits(uint64_t x) noexcept { must(own<AnyScalar>(*this).set_coll(nonzero(x))); }
void SExpr::set_cpos_bits(uint64_t x) noexcept { must(own<AnyScalar>(*this).set_cpos(nonzero(x))); }

void SExpr::set_key(uint64_t x) noexcept { must(own<AnyScalar>(*this).set_key(nonzero(x))); }
void SExpr::set_name(std::string_view x) noexcept
{
    must(own<AnyScalar>(*this).set_name(x.empty() ? std::nullopt : std::optional(x)));
}

void SExpr::set_args(const std::vector<SExpr>& x) noexcept
{
    switch (code_of<SK4>(n_)) {
        case SK4::Call: return must(own<l4ir::Call>(*this).set_args(seq(d_, x)));
        case SK4::Case: return must(own<l4ir::Case>(*this).set_args(seq(d_, x)));
        case SK4::Cast:
            if (x.size() != 1 || !x[0]) failed("a cast of other than one argument");
            return must(own<l4ir::Cast>(*this).set_arg(typed(x[0])));
        case SK4::Test: return must(own<l4ir::Test>(*this).set_args(seq(d_, x)));
        case SK4::Sub: return must(own<l4ir::Sub>(*this).set_corr(opt_seq(d_, x)));
        case SK4::JsonExpr: return must(own<l4ir::JsonExpr>(*this).set_args(seq(d_, x)));
        default:
            if (!x.empty()) failed("arguments of a scalar without them");
    }
}

void SExpr::set_else(const SExpr& x) noexcept
{
    if (code_of<SK4>(n_) == SK4::Case) must(own<l4ir::Case>(*this).set_otherwise(opt(x)));
    else if (code_of<SK4>(n_) == SK4::JsonExpr) must(own<l4ir::JsonExpr>(*this).set_otherwise(opt(x)));
    else if (x) failed("an ELSE of a scalar without one");
}

void SExpr::set_lhs(const SExpr& x) noexcept
{
    if (code_of<SK4>(n_) == SK4::Sub) must(own<l4ir::Sub>(*this).set_lhs(opt(x)));
    else if (code_of<SK4>(n_) == SK4::JsonExpr) must(own<l4ir::JsonExpr>(*this).set_lhs(opt(x)));
    else if (x) failed("a left side of a scalar without one");
}

void SExpr::set_items(const std::vector<SExpr>& x) noexcept
{
    if (code_of<SK4>(n_) == SK4::Call) must(own<l4ir::Call>(*this).set_items(opt_seq(d_, x)));
    else if (code_of<SK4>(n_) == SK4::Sub) must(own<l4ir::Sub>(*this).set_items(opt_seq(d_, x)));
    else if (!x.empty()) failed("items of a scalar without them");
}

void SExpr::set_sub(const RExpr& x) noexcept
{
    if (code_of<SK4>(n_) != SK4::Sub || !x) failed("a query of a scalar without one");
    must(own<l4ir::Sub>(*this).set_rel(typed(x)));
}

void SExpr::set_jspec(std::shared_ptr<const JsonExprSpec> x) noexcept
{
    must(own<l4ir::JsonExpr>(*this).set_spec(d_->object(d_->env().jspecs, x)));
}

void SExpr::set_ufn(FunctionP x) noexcept
{
    must(own<l4ir::Call>(*this).set_ufn(d_->object(d_->env().functions, x)));
}

SExpr SList::at(size_t i) const noexcept
{
    if (one_) return SExpr(d_, one_);
    return SExpr(d_, raw_of(lw::as_tinymap_ref(a_.get(i), d_->holder())));
}

SExpr new_scalar(BK k, const SqlType& t)
{
    BindDoc* const d = bind_doc;
    if (!d) failed("a scalar made outside a binder");
    auto& w = d->writ();
    auto made = [&](auto n) {
        must(n.set_ty(l4::pack(t)));
        return SExpr(d, raw_of(n.idl_map_.borrow()));
    };
    auto test = [&](uint8_t op) {
        auto n = must(l4ir::Test::make(w));
        must(n.set_op(op));
        return made(std::move(n));
    };
    auto sub = [&](uint8_t op) {
        auto n = must(l4ir::Sub::make(w));
        must(n.set_op(op));
        return made(std::move(n));
    };
    auto slot = [&](uint8_t of) {
        auto n = must(l4ir::Slot::make(w));
        must(n.set_of(of));
        must(n.set_index(int32_t(0)));
        return made(std::move(n));
    };
    // A field a schema requires is there from the start: the node may be read before it is set.
    switch (k) {
        case BK::column: {
            auto n = must(l4ir::Col::make(w));
            must(n.set_i(0));
            return made(std::move(n));
        }
        case BK::outer: {
            auto n = must(l4ir::Outer::make(w));
            must(n.set_i(0));
            return made(std::move(n));
        }
        case BK::constant: return made(must(l4ir::Lit::make(w)));
        case BK::param: {
            auto n = must(l4ir::Param::make(w));
            must(n.set_n(0));
            return made(std::move(n));
        }
        case BK::call: return made(must(l4ir::Call::make(w)));
        case BK::case_: return made(must(l4ir::Case::make(w)));
        case BK::cast: return made(must(l4ir::Cast::make(w)));
        case BK::is_null: return test(1);
        case BK::is_bool: return test(2);
        case BK::is_distinct: return test(3);
        case BK::in_list: return test(4);
        case BK::like: return test(5);
        case BK::any_array: return test(6);
        case BK::exists: return sub(1);
        case BK::scalar_sub: return sub(2);
        case BK::in_sub: return sub(3);
        case BK::array_sub: return sub(4);
        case BK::agg: return slot(1);
        case BK::window: return slot(2);
        case BK::srf: return slot(3);
        case BK::json_expr: return made(must(l4ir::JsonExpr::make(w)));
        case BK::dl: {
            auto n = must(l4ir::Call::make(w));
            must(n.set_dl(uint8_t(0)));
            return made(std::move(n));
        }
    }
    failed("a scalar of a kind the binder does not make");
}

SExpr clone(const SExpr& e)
{
    // Its fields' values shared: a field is replaced, never changed in place.
    BindDoc* const d = e.doc();
    const auto from = map_ref(d, e.raw());
    auto m = must(d->writ().make_tiny_map_view(from.capacity()));
    m.set_schema_type_code(from.schema_type_code());
    for (uint64_t b = from.bitmap(); b; b &= b - 1) {
        const auto k = uint8_t(std::countr_zero(b));
        must(m.put(k, from.get(k)));
    }
    return SExpr(d, raw_of(m.borrow()));
}

RowEngineOps row_engine;

// ---- relations

l4ir::Rel::Ref RExpr::ref() const noexcept { return l4ir::Rel::Ref::idl_read(map_ref(d_, n_)); }

PK RExpr::get_kind() const noexcept
{
    switch (code_of<RK4>(n_)) {
        case RK4::Values: return as<l4ir::Values>(*this).unit() ? PK::one : PK::values;
        case RK4::Get: {
            const auto g = as<l4ir::Get>(*this);
            return g.table() ? PK::scan : g.ext() ? PK::external : PK::worktable;
        }
        case RK4::Filter: return PK::filter;
        case RK4::Map: return PK::project;
        case RK4::Join: return PK::join;
        case RK4::Reduce: return PK::aggregate;
        case RK4::Distinct: return PK::distinct;
        case RK4::TopK: return as<l4ir::TopK>(*this).presorted() ? PK::limit : PK::sort;
        case RK4::Window: return PK::window;
        case RK4::FlatMap: return as<l4ir::FlatMap>(*this).srfs() ? PK::project_set : PK::range;
        case RK4::SetOp: return PK::setop;
        case RK4::LetRec: return as<l4ir::LetRec>(*this).body() ? PK::with : PK::recursive;
        case RK4::Apply: return PK::lateral;
        case RK4::Program: return PK::program;
    }
    failed("a relation of no kind");
}

TypeList RExpr::get_types() const noexcept { return TypeList(as<AnyRel>(*this).types()); }

NameList RExpr::get_names() const noexcept
{
    const auto n = as<AnyRel>(*this).names();
    return n ? NameList(*n) : NameList();
}

std::vector<ColumnOrigin> RExpr::get_origins() const
{
    std::vector<ColumnOrigin> r;
    if (const auto os = as<AnyRel>(*this).origins()) {
        r.reserve(os->size());
        for (const int64_t x: *os) r.push_back(ColumnOrigin{uint32_t(uint64_t(x) >> 16), int16_t(uint16_t(uint64_t(x)))});
    }
    return r;
}

std::vector<bool> RExpr::get_coll_explicit() const
{
    const auto b = as<AnyRel>(*this).cexp();
    return b ? std::vector<bool>(b->begin(), b->end()) : std::vector<bool>{};
}

RExpr RExpr::get_in() const noexcept
{
    switch (code_of<RK4>(n_)) {
        case RK4::Filter: return handle(d_, as<l4ir::Filter>(*this).input());
        case RK4::Map: return handle(d_, as<l4ir::Map>(*this).input());
        case RK4::Join: {
            const auto in = as<l4ir::Join>(*this).inputs();
            return in.empty() ? RExpr() : handle(d_, in[0]);
        }
        case RK4::Reduce: return handle(d_, as<l4ir::Reduce>(*this).input());
        case RK4::Distinct: return handle(d_, as<l4ir::Distinct>(*this).input());
        case RK4::TopK: return handle(d_, as<l4ir::TopK>(*this).input());
        case RK4::Window: return handle(d_, as<l4ir::Window>(*this).input());
        case RK4::FlatMap: return handle(d_, as<l4ir::FlatMap>(*this).input());
        case RK4::SetOp: return handle(d_, as<l4ir::SetOp>(*this).inputs()[0]);
        case RK4::LetRec: {
            const auto l = as<l4ir::LetRec>(*this);
            return l.body() ? handle(d_, l.body()) : handle(d_, l.bindings()[0].init());
        }
        case RK4::Apply: return handle(d_, as<l4ir::Apply>(*this).input());
        default: return {};
    }
}

RExpr RExpr::get_in2() const noexcept
{
    switch (code_of<RK4>(n_)) {
        case RK4::Join: {
            const auto in = as<l4ir::Join>(*this).inputs();
            return in.size() < 2 ? RExpr() : handle(d_, in[1]);
        }
        case RK4::SetOp: return handle(d_, as<l4ir::SetOp>(*this).inputs()[1]);
        case RK4::LetRec: return handle(d_, as<l4ir::LetRec>(*this).bindings()[0].step());      // (none of a `with`)
        case RK4::Apply: return handle(d_, as<l4ir::Apply>(*this).inner());
        default: return {};
    }
}

std::vector<RExpr> RExpr::get_inputs() const
{
    std::vector<RExpr> r;
    if (code_of<RK4>(n_) == RK4::Join) {
        for (const auto& x: as<l4ir::Join>(*this).inputs()) r.push_back(handle(d_, x));
        return r;
    }
    if (code_of<RK4>(n_) == RK4::Program) {
        for (const auto& x: as<l4ir::Program>(*this).inputs()) r.push_back(handle(d_, x));
        return r;
    }
    if (code_of<RK4>(n_) == RK4::LetRec) {
        const auto l = as<l4ir::LetRec>(*this);
        for (size_t i = 0; i < l.bindings().size(); i++) {
            r.push_back(handle(d_, l.bindings()[i].init()));
            if (const auto step = l.bindings()[i].step()) r.push_back(handle(d_, *step));
        }
        if (const auto body = l.body()) r.push_back(handle(d_, *body));
        return r;
    }
    if (auto a = get_in()) r.push_back(a);
    if (auto b = get_in2()) r.push_back(b);
    return r;
}

ColMarks RExpr::get_cols_used() const { return d_->marks(*this); }

std::vector<std::vector<SExpr>> RExpr::get_rows() const
{
    std::vector<std::vector<SExpr>> r;
    if (code_of<RK4>(n_) != RK4::Values) return r;
    if (const auto rows = as<l4ir::Values>(*this).rows()) {
        for (const auto& x: *rows) r.push_back(list_of(d_, x.items()));
    }
    return r;
}

SExpr RExpr::get_pred() const noexcept
{
    switch (code_of<RK4>(n_)) {
        case RK4::Filter: return handle(d_, as<l4ir::Filter>(*this).pred());
        case RK4::Join: return handle(d_, as<l4ir::Join>(*this).pred());
        case RK4::Apply: return handle(d_, as<l4ir::Apply>(*this).pred());
        default: return {};
    }
}

SList RExpr::get_exprs() const noexcept
{
    switch (code_of<RK4>(n_)) {
        case RK4::Map: return list_of(d_, as<l4ir::Map>(*this).scalars());
        case RK4::Join: return list_of(d_, as<l4ir::Join>(*this).preds());
        case RK4::Reduce: return list_of(d_, as<l4ir::Reduce>(*this).keys());
        case RK4::Distinct: return list_of(d_, as<l4ir::Distinct>(*this).keys());
        case RK4::TopK: return list_of(d_, as<l4ir::TopK>(*this).keys());
        case RK4::FlatMap: return list_of(d_, as<l4ir::FlatMap>(*this).range());
        case RK4::Apply: return list_of(d_, as<l4ir::Apply>(*this).corr());
        default: return {};
    }
}

std::vector<SAgg> aggregates_of(const RExpr& r)
{
    std::vector<SAgg> out;
    const auto as_ = as<l4ir::Reduce>(r).aggs();
    BindDoc* const d = r.doc();
    const auto bools = [](const auto& b) { return b ? std::vector<bool>(b->begin(), b->end()) : std::vector<bool>(); };
    for (size_t i = 0; as_ && i < as_->size(); i++) {
        const l4ir::Agg::Ref a = (*as_)[i];
        SAgg s;
        s.fn = AggFn(a.func());
        s.type = l4::unpack(a.ty());
        s.distinct = a.distinct().value_or(0);
        s.arg = handle(d, a.arg());
        s.arg2 = handle(d, a.arg2());
        s.order = list_of(d, a.order());
        s.desc = bools(a.desc());
        s.nulls_first = bools(a.nulls_first());
        s.filter = handle(d, a.filter());
        s.json_flags = a.json_flags().value_or(0);
        s.raw = handle(d, a.raw());
        s.raw2 = handle(d, a.raw2());
        s.witnesses = list_of(d, a.witnesses());
        s.direct = list_of(d, a.direct());
        out.push_back(std::move(s));
    }
    return out;
}

JoinKind RExpr::get_join() const noexcept
{
    if (code_of<RK4>(n_) == RK4::Join) return JoinKind(as<l4ir::Join>(*this).kind());
    if (code_of<RK4>(n_) == RK4::Apply) return JoinKind(as<l4ir::Apply>(*this).kind());
    return JoinKind::inner;
}

int RExpr::get_cte() const noexcept
{
    if (code_of<RK4>(n_) == RK4::Get) return as<l4ir::Get>(*this).work().value_or(0);
    if (code_of<RK4>(n_) == RK4::LetRec) return as<l4ir::LetRec>(*this).bindings()[0].work();
    return 0;
}

void RExpr::set_name(size_t i, std::string_view x) noexcept
{
    const NameList was = get_names();
    auto ns = must(Seq<std::string_view>::make(d_->writ(), std::max<size_t>(was.size(), 1)));
    for (size_t k = 0; k < was.size(); k++) must(ns.push_back(k == i ? x : was[k]));
    must(own<AnyRel>(*this).set_names(ns));
}

void RExpr::set_origins(const std::vector<ColumnOrigin>& x) noexcept
{
    if (x.empty()) return must(own<AnyRel>(*this).set_origins(std::nullopt));
    auto os = must(Seq<int64_t>::make(d_->writ(), x.size()));
    for (const auto& o: x) must(os.push_back(int64_t(uint64_t(o.table_oid) << 16 | uint16_t(o.column))));
    must(own<AnyRel>(*this).set_origins(os));
}

void RExpr::set_cols_used(ColMarks x) { d_->set_marks(*this, std::move(x)); }

void RExpr::set_pred(const SExpr& x) noexcept
{
    if (code_of<RK4>(n_) != RK4::Apply) failed("a predicate set on other than a LATERAL join");
    must(own<l4ir::Apply>(*this).set_pred(opt(x)));
}

// ---- the document

BindDoc::BindDoc(StoreAccess& st): doc_(must(lw::make_pooled_doc(4096)))
{
    env_.st = &st;
}
BindDoc::~BindDoc() = default;

std::shared_ptr<BindDoc> BindDocH::bind_doc_shared(StoreAccess& st)
{
    return bind_doc && bind_doc->env().st == &st ? bind_doc->shared_from_this() : std::make_shared<BindDoc>(st);
}

ColMarks BindDoc::marks(const RExpr& p) const
{
    auto it = marks_.find(p.raw());
    return it == marks_.end() ? nullptr : it->second.second;
}

void BindDoc::set_marks(const RExpr& p, ColMarks m)
{
    if (m) {
        marks_.insert_or_assign(p.raw(), std::pair(p, std::move(m)));
        return;
    }
    marks_.erase(p.raw());
}

void BindDoc::write_marks()
{
    for (const auto& [id, m]: marks_) {
        // (One compiled already: this is inside another compile, whose planner bound an
        // expression, a partition key's.)
        if (!compiled(id)) must(own<AnyRel>(m.first).set_used(std::span<const uint8_t>(*m.second)));
    }
}

void BindDoc::forget_marks()
{
    std::erase_if(marks_, [&](const auto& m) { return compiled(m.first); });
}

std::string BindDoc::text(const RExpr& r) const { return r ? l4::print(r.ref(), l4_names(env_)) : std::string(); }
std::string BindDoc::text(const SExpr& e) const { return e ? l4::print(e.ref(), l4_names(env_)) : std::string(); }

Expected<lw::WritCtr> BindDoc::copy_of(const RExpr& r)
{
    LOGOS_TRY(auto copy, lw::WritCtr::make(1024));
    LOGOS_TRY(auto root, l4ir::Result::make(copy));
    LOGOS_TRY_VOID(root.set_body(typed(r)));   // (another document's: its deep copy)
    copy.set_root(root.idl_map_.to_anyval());
    return copy;
}

// ---- the makers (relation.hpp)

namespace make {

namespace {

// A relation's node: made, its columns' types and names set by the maker.
template <class N> struct Made {
    BindDoc* d;
    N n;
    explicit Made(BindDoc* doc): d(doc), n(must(N::make(doc->writ()))) {}
    RExpr done() const { return RExpr(d, raw_of(n.idl_map_.borrow())); }

    void types(const std::vector<SqlType>& ts)
    {
        auto s = must(Seq<int64_t>::make(d->writ(), std::max<size_t>(ts.size(), 1)));
        for (const auto& t: ts) must(s.push_back(l4::pack(t)));
        must(n.set_types(s));
    }
    template <class S> void names(const std::vector<S>& ns)
    {
        if (ns.empty()) return;
        auto s = must(Seq<std::string_view>::make(d->writ(), ns.size()));
        for (const auto& x: ns) must(s.push_back(std::string_view(x)));
        must(n.set_names(s));
    }
    // `in`'s columns, the sequences shared.
    void columns_of(const RExpr& in)
    {
        const auto r = as<AnyRel>(in);
        must(n.set_types(r.types().idl_own()));
        if (const auto ns = r.names()) must(n.set_names(ns->idl_own()));
    }
    void explicit_colls(const std::vector<bool>& b)
    {
        const Bytes x(b);
        must(n.set_cexp(x.opt()));
    }
};

BindDoc* doc()
{
    if (!bind_doc) failed("a relation made outside a binder");
    return bind_doc;
}

// The columns of `ps` side by side.
struct Columns {
    std::vector<SqlType> types;
    std::vector<std::string_view> names;
    void add(const RExpr& p)
    {
        for (const auto& t: p.get_types()) types.push_back(t);
        for (const auto& s: p.get_names()) names.push_back(s);
    }
};

l4ir::Agg agg(BindDoc* d, const SAgg& a)
{
    auto n = must(l4ir::Agg::make(d->writ()));
    const Bytes desc(a.desc), nf(a.nulls_first);
    must(n.set_func(uint8_t(a.fn)));
    must(n.set_ty(l4::pack(a.type)));
    must(n.set_distinct(flag(a.distinct)));
    must(n.set_arg(opt(a.arg)));
    must(n.set_arg2(opt(a.arg2)));
    must(n.set_order(opt_seq(d, a.order)));
    must(n.set_desc(desc.opt()));
    must(n.set_nulls_first(nf.opt()));
    must(n.set_filter(opt(a.filter)));
    must(n.set_json_flags(nonzero(a.json_flags)));
    must(n.set_raw(opt(a.raw)));
    must(n.set_raw2(opt(a.raw2)));
    must(n.set_witnesses(opt_seq(d, a.witnesses)));
    must(n.set_direct(opt_seq(d, a.direct)));
    return n;
}

bool agg_default(const SAgg& a)
{
    return a.fn == AggFn{} && !a.distinct && !a.arg && !a.arg2 && a.order.empty() && a.desc.empty() && a.nulls_first.empty() && !a.filter &&
           a.type == SqlType{} && a.type.coll == 0 && !a.json_flags && !a.raw && !a.raw2 && a.witnesses.empty() && a.direct.empty();
}

l4ir::WinSpec win(BindDoc* d, const SWin& w)
{
    auto n = must(l4ir::WinSpec::make(d->writ()));
    const Bytes desc(w.desc), nf(w.nulls_first);
    must(n.set_func(uint8_t(w.fn)));
    must(n.set_ty(l4::pack(w.type)));
    must(n.set_args(opt_seq(d, w.args)));
    if (w.fn == WinFn::aggregate || !agg_default(w.agg)) must(n.set_agg(agg(d, w.agg)));
    must(n.set_partition(opt_seq(d, w.partition)));
    must(n.set_order(opt_seq(d, w.order)));
    must(n.set_desc(desc.opt()));
    must(n.set_nulls_first(nf.opt()));
    must(n.set_mode(uint8_t(w.mode)));
    must(n.set_start(uint8_t(w.start.kind)));
    must(n.set_start_n(opt(w.start.n)));
    must(n.set_end(uint8_t(w.end.kind)));
    must(n.set_end_n(opt(w.end.n)));
    must(n.set_exclude(nonzero(uint8_t(w.exclude))));
    return n;
}

l4ir::Srf srf(BindDoc* d, const SSrf& s)
{
    auto n = must(l4ir::Srf::make(d->writ()));
    must(n.set_kind(uint8_t(s.kind)));
    must(n.set_ty(l4::pack(s.type)));
    must(n.set_args(opt_seq(d, s.args)));
    must(n.set_tsrf(nonzero(s.tsrf)));
    must(n.set_jsrf(nonzero(uint8_t(s.jsrf))));
    must(n.set_jrec(nonzero(s.jrec)));
    if (s.shape != -1) must(n.set_shape(s.shape));
    if (s.bshape != -1) must(n.set_bshape(s.bshape));
    if (s.col != -1) must(n.set_col(int32_t(s.col)));
    if (s.jtable) must(n.set_jtable(d->object(d->env().jtables, s.jtable)));
    if (s.ufn) must(n.set_ufn(d->object(d->env().functions, s.ufn)));
    return n;
}

Seq<l4ir::Rel> inputs(BindDoc* d, std::initializer_list<RExpr> ps)
{
    auto s = must(Seq<l4ir::Rel>::make(d->writ(), std::max<size_t>(ps.size(), 1)));
    for (const auto& p: ps) must(s.push_back(typed(p)));
    return s;
}

}   // namespace

RExpr one()
{
    Made<l4ir::Values> m(doc());
    m.types({});
    must(m.n.set_unit(uint8_t(1)));
    return m.done();
}

RExpr values(std::vector<std::vector<SExpr>> rows, std::vector<SqlType> types, std::vector<std::string> names, std::vector<bool> coll_explicit)
{
    Made<l4ir::Values> m(doc());
    m.types(types);
    m.names(names);
    m.explicit_colls(coll_explicit);
    auto rs = must(Seq<l4ir::Row>::make(m.d->writ(), std::max<size_t>(rows.size(), 1)));
    for (const auto& r: rows) {
        auto row = must(l4ir::Row::make(m.d->writ()));
        must(row.set_items(seq(m.d, r)));
        must(rs.push_back(row));
    }
    must(m.n.set_rows(rs));
    return m.done();
}

RExpr scan(std::shared_ptr<Table> table)
{
    Made<l4ir::Get> m(doc());
    Columns cs;
    for (const auto& c: table->cols) {
        cs.types.push_back(c.type);
        cs.names.push_back(c.name);
    }
    m.types(cs.types);
    m.names(cs.names);
    must(m.n.set_table(m.d->object(m.d->env().tables, table)));
    auto p = m.done();
    p.set_cols_used(std::make_shared<std::vector<uint8_t>>(table->cols.size(), uint8_t(0)));
    return p;
}

RExpr external(std::shared_ptr<const External> ext)
{
    Made<l4ir::Get> m(doc());
    m.types(ext->types);
    m.names(ext->cols);
    must(m.n.set_ext(m.d->object(m.d->env().externals, ext)));
    if (const int32_t k = scan_pattern_of(*ext); k != -1) must(m.n.set_pattern(k));
    return m.done();
}

RExpr worktable(int cte, std::vector<SqlType> types, std::vector<std::string> names, std::shared_ptr<std::vector<uint8_t>> cols_used)
{
    Made<l4ir::Get> m(doc());
    m.types(types);
    m.names(names);
    must(m.n.set_work(int32_t(cte)));
    auto p = m.done();
    if (cols_used) p.set_cols_used(std::move(cols_used));
    return p;
}

RExpr series(std::vector<SExpr> args, SqlType type, std::string name, bool unnest)
{
    Made<l4ir::FlatMap> m(doc());
    m.types({type});
    m.names(std::vector<std::string>{std::move(name)});
    must(m.n.set_input(typed(one())));
    must(m.n.set_range(seq(m.d, args)));
    must(m.n.set_series(flag(true)));
    must(m.n.set_unnest(flag(unnest)));
    return m.done();
}

RExpr range(std::vector<SExpr> args, SqlType type, std::string name)
{
    Made<l4ir::FlatMap> m(doc());
    m.types({type});
    m.names(std::vector<std::string>{std::move(name)});
    must(m.n.set_input(typed(one())));
    must(m.n.set_range(seq(m.d, args)));
    return m.done();
}

RExpr project_set(RExpr in, std::vector<SSrf> srfs, std::vector<std::string> names)
{
    Made<l4ir::FlatMap> m(doc());
    Columns cs;
    cs.add(in);
    for (const auto& s: srfs) cs.types.push_back(s.type);
    for (const auto& s: names) cs.names.push_back(s);
    m.types(cs.types);
    m.names(cs.names);
    must(m.n.set_input(typed(in)));
    auto ss = must(Seq<l4ir::Srf>::make(m.d->writ(), std::max<size_t>(srfs.size(), 1)));
    for (const auto& s: srfs) must(ss.push_back(srf(m.d, s)));
    must(m.n.set_srfs(ss));
    return m.done();
}

RExpr project(RExpr in, std::vector<SExpr> exprs, std::vector<std::string> names)
{
    std::vector<SqlType> types;
    types.reserve(exprs.size());
    for (const auto& e: exprs) types.push_back(e.get_type());
    return project(std::move(in), std::move(exprs), std::move(names), std::move(types));
}

RExpr project(RExpr in, std::vector<SExpr> exprs, std::vector<std::string> names, std::vector<SqlType> types)
{
    Made<l4ir::Map> m(doc());
    m.types(types);
    m.names(names);
    must(m.n.set_input(typed(in)));
    must(m.n.set_scalars(seq(m.d, exprs)));
    return m.done();
}

RExpr program(std::string_view text, const std::vector<RExpr>& tables, std::vector<SqlType> types, const std::vector<std::string>& names)
{
    Made<l4ir::Program> m(doc());
    m.types(types);
    m.names(names);
    auto s = must(Seq<l4ir::Rel>::make(m.d->writ(), std::max<size_t>(tables.size(), 1)));
    for (const auto& t: tables) must(s.push_back(typed(t)));
    must(m.n.set_inputs(s));
    must(m.n.set_text(text));
    return m.done();
}

RExpr filter(RExpr in, SExpr pred)
{
    Made<l4ir::Filter> m(doc());
    m.columns_of(in);
    must(m.n.set_input(typed(in)));
    must(m.n.set_pred(typed(pred)));
    return m.done();
}

RExpr aggregate(RExpr in, std::vector<SExpr> keys, std::vector<SAgg> aggs)
{
    Made<l4ir::Reduce> m(doc());
    Columns cs;
    for (const auto& k: keys) {
        cs.types.push_back(k.get_type());
        cs.names.push_back("?group?");
    }
    for (const auto& a: aggs) {
        cs.types.push_back(a.type);
        cs.names.push_back("?agg?");
        for (const auto& w: a.witnesses) {
            cs.types.push_back(w.get_type());
            cs.names.push_back("?agg?");
        }
    }
    m.types(cs.types);
    m.names(cs.names);
    must(m.n.set_input(typed(in)));
    must(m.n.set_keys(opt_seq(m.d, keys)));
    if (!aggs.empty()) {
        auto as = must(Seq<l4ir::Agg>::make(m.d->writ(), aggs.size()));
        for (const auto& a: aggs) must(as.push_back(agg(m.d, a)));
        must(m.n.set_aggs(as));
    }
    return m.done();   // count_rows: the lowering's, by what its input is planned to
}

RExpr window(RExpr in, std::vector<SWin> wins, const char* name)
{
    Made<l4ir::Window> m(doc());
    Columns cs;
    cs.add(in);
    for (const auto& w: wins) {
        cs.types.push_back(w.type);
        cs.names.push_back(name);
    }
    m.types(cs.types);
    m.names(cs.names);
    must(m.n.set_input(typed(in)));
    auto ws = must(Seq<l4ir::WinSpec>::make(m.d->writ(), std::max<size_t>(wins.size(), 1)));
    for (const auto& w: wins) must(ws.push_back(win(m.d, w)));
    must(m.n.set_specs(ws));
    return m.done();
}

RExpr setop(SetOp op, bool all, RExpr l, RExpr r, std::vector<SqlType> types, std::vector<bool> coll_explicit)
{
    Made<l4ir::SetOp> m(doc());
    m.types(types);
    if (const auto ns = as<AnyRel>(l).names()) must(m.n.set_names(ns->idl_own()));
    m.explicit_colls(coll_explicit);
    must(m.n.set_inputs(inputs(m.d, {l, r})));
    must(m.n.set_op(uint8_t(op)));
    must(m.n.set_all(flag(all)));
    return m.done();
}

RExpr recursive(RExpr anchor, RExpr term, bool all, int cte, const std::string& name, std::vector<std::string> names)
{
    Made<l4ir::LetRec> m(doc());
    must(m.n.set_types(as<AnyRel>(anchor).types().idl_own()));
    m.names(names);
    auto b = must(l4ir::Binding::make(m.d->writ()));
    must(b.set_work(int32_t(cte)));
    must(b.set_name(name));
    must(b.set_merge(uint8_t(all ? 1 : 0)));
    must(b.set_init(typed(anchor)));
    must(b.set_step(typed(term)));
    auto bs = must(Seq<l4ir::Binding>::make(m.d->writ(), 1));
    must(bs.push_back(b));
    must(m.n.set_bindings(bs));
    return m.done();
}

RExpr with(const std::vector<Let>& lets, RExpr body)
{
    Made<l4ir::LetRec> m(doc());
    m.columns_of(body);
    auto bs = must(Seq<l4ir::Binding>::make(m.d->writ(), lets.size()));
    for (const Let& x: lets) {
        auto b = must(l4ir::Binding::make(m.d->writ()));
        must(b.set_work(int32_t(x.work)));
        must(b.set_merge(uint8_t(x.group ? 0 : 1)));
        must(b.set_init(typed(x.rows)));
        if (x.step) must(b.set_step(typed(x.step)));
        must(b.set_name(x.name));
        if (x.group) must(b.set_group(int32_t(*x.group)));
        if (x.whole) must(b.set_whole(1));
        if (!x.choice.empty()) {
            size_t n = x.choice.size();
            for (const auto& k: x.choice) n += k.size();
            auto cs = must(Seq<int32_t>::make(m.d->writ(), n));
            for (const auto& k: x.choice) {
                for (const int c: k) must(cs.push_back(int32_t(c)));
                must(cs.push_back(-1));
            }
            must(b.set_choice(cs));
        }
        must(bs.push_back(b));
    }
    must(m.n.set_bindings(bs));
    must(m.n.set_body(typed(body)));
    return m.done();
}

RExpr sort(RExpr in, const std::vector<SortKey>& keys)
{
    Made<l4ir::TopK> m(doc());
    m.columns_of(in);
    must(m.n.set_input(typed(in)));
    std::vector<SExpr> ks;
    std::vector<bool> desc, nulls_first;
    const TypeList types = in.get_types();
    for (const auto& k: keys) {
        ks.push_back(binder_impl::colref(k.col, types[size_t(k.col)]));
        desc.push_back(k.desc);
        nulls_first.push_back(k.nulls_first);
    }
    const Bytes d(desc), n(nulls_first);
    must(m.n.set_keys(opt_seq(m.d, ks)));
    must(m.n.set_desc(d.opt()));
    must(m.n.set_nulls_first(n.opt()));
    return m.done();
}

RExpr distinct(RExpr in, const std::vector<int>& cols)
{
    Made<l4ir::Distinct> m(doc());
    m.columns_of(in);
    must(m.n.set_input(typed(in)));
    std::vector<SExpr> ks;
    const TypeList types = in.get_types();
    for (int c: cols) ks.push_back(binder_impl::colref(c, types[size_t(c)]));
    must(m.n.set_keys(opt_seq(m.d, ks)));
    return m.done();
}

RExpr limit(RExpr in, SExpr limit, SExpr offset, bool with_ties, std::vector<SExpr> ties)
{
    Made<l4ir::TopK> m(doc());
    m.columns_of(in);
    must(m.n.set_input(typed(in)));
    must(m.n.set_keys(opt_seq(m.d, ties)));
    must(m.n.set_limit(opt(limit)));
    must(m.n.set_offset(opt(offset)));
    must(m.n.set_ties(flag(with_ties)));
    must(m.n.set_presorted(uint8_t(1)));
    return m.done();
}

RExpr lateral(RExpr body, std::vector<SExpr> corr, const std::optional<Groups>& groups)
{
    Made<l4ir::Apply> m(doc());
    m.columns_of(body);
    must(m.n.set_inner(typed(body)));
    must(m.n.set_kind(uint8_t(JoinKind::inner)));
    must(m.n.set_corr(opt_seq(m.d, corr)));
    if (groups) {
        must(m.n.set_groups(typed(groups->rows)));
        must(m.n.set_vals(opt_seq(m.d, groups->vals)));
        must(m.n.set_none(opt_seq(m.d, groups->none)));
    }
    return m.done();
}

RExpr lateral_join(const RExpr& unit, RExpr in, const std::vector<int>& map, JoinKind join)
{
    if (!in) in = one();
    Made<l4ir::Apply> m(doc());
    Columns cs;
    cs.add(in);
    cs.add(unit);
    m.types(cs.types);
    m.names(cs.names);
    std::vector<SExpr> corr;
    for (const auto& e: unit.get_exprs()) corr.push_back(remap(e, map));
    must(m.n.set_input(typed(in)));
    must(m.n.set_inner(typed(unit.get_in2())));
    must(m.n.set_kind(uint8_t(join)));
    must(m.n.set_corr(opt_seq(m.d, corr)));
    return m.done();
}

Expected<RExpr> block(StoreAccess&, std::vector<SUnit> units, std::vector<SExpr> conjuncts, int)
{
    Made<l4ir::Join> m(doc());
    Columns cs;
    for (const auto& u: units) cs.add(u.plan);
    m.types(cs.types);
    m.names(cs.names);
    auto ins = must(Seq<l4ir::Rel>::make(m.d->writ(), std::max<size_t>(units.size(), 1)));
    for (const auto& u: units) must(ins.push_back(typed(u.plan)));
    must(m.n.set_unplanned(uint8_t(1)));
    must(m.n.set_inputs(ins));
    must(m.n.set_kind(uint8_t(JoinKind::inner)));
    must(m.n.set_preds(opt_seq(m.d, conjuncts)));
    return m.done();
}

bool is_block(const RExpr& r)
{
    if (code_of<RK4>(r.raw()) != RK4::Join) return false;
    const auto j = as<l4ir::Join>(r);
    const JoinKind kind = JoinKind(j.kind());
    return j.unplanned() && !j.pair() && !j.dl() && (kind == JoinKind::inner || kind == JoinKind::cross) && !j.inputs().empty();
}

const Table* table_of(const RExpr& r)
{
    if (code_of<RK4>(r.raw()) != RK4::Get) return nullptr;
    const auto t = as<l4ir::Get>(r).table();
    return t ? r.doc()->env().tables[*t].get() : nullptr;
}

RExpr outer_join(StoreAccess&, JoinKind kind, RExpr lp, RExpr rp, SExpr cond, int lo, int, int width)
{
    Made<l4ir::Join> m(doc());
    Columns cs;
    cs.add(lp);
    cs.add(rp);
    m.types(cs.types);
    m.names(cs.names);
    must(m.n.set_unplanned(uint8_t(1)));
    must(m.n.set_inputs(inputs(m.d, {lp, rp})));
    must(m.n.set_kind(uint8_t(kind)));
    must(m.n.set_pair(flag(kind == JoinKind::inner || kind == JoinKind::cross)));
    if (cond) {
        // Its ON over the two sides (the FROM's slots lo.. as 0..).
        if (lo) {
            std::vector<int> local(size_t(width), 0);
            for (int i = lo; i < width; i++) local[size_t(i)] = i - lo;
            cond = remap(cond, local);
        }
        must(m.n.set_pred(typed(cond)));
    }
    return m.done();
}

}   // namespace make
}   // namespace memoria::sql

