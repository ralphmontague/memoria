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

// The operations on scalars that the binder and the row engine's planner share, over the
// interface both representations have (get_kind, get_args, ...): keys, remapping, slots,
// conjuncts, collations, immutability. Their definitions: instantiated for the binder's
// scalars in scalar_ops.cpp, for the row engine's in exec/row_scalars.cpp.

#pragma once

#include "internal.hpp"
#include "../ir/chains.hpp"

namespace memoria::sql {

// An integer's decimal digits appended (key_text's).
inline void put_int(std::string& k, int64_t v)
{
    char buf[24];
    k.append(buf, std::to_chars(buf, buf + sizeof buf, v).ptr);
}

// A node's key (docs/sql-plan-cache-design.md, K): a hash of what its text (key_text) has but
// for its subquery, an address; OwnKey is clear in it.
class KeyHash {
public:
    void add(uint64_t x) noexcept
    {
        h_ = (h_ ^ x) * 0x9e3779b97f4a7c15u;
        h_ ^= h_ >> 32;
    }
    void add(std::string_view s) noexcept { add(std::hash<std::string_view>()(s)); }
    uint64_t get() const noexcept { return (h_ & ~OwnKey) | 1; }   // 0: a node without a key

private:
    uint64_t h_ = 0x2545f4914f6cdd1du;
};

// The number a node's payload adds to its key: its slot, its function.
template <class N> std::pair<int64_t, int64_t> key_payload(const N& e)
{
    switch (e.get_kind()) {
        case BK::column: case BK::outer: case BK::param: case BK::agg: case BK::window: case BK::srf: return {e.get_index(), 0};
        case BK::call: return {int64_t(e.get_fn()), e.get_fn() == Fn::user && e.get_ufn() ? int64_t(e.get_ufn()->oid) : 0};
        case BK::any_array: return {int64_t(e.get_fn()), e.get_index()};
        case BK::dl: return {int64_t(e.get_dl()), 0};
        default: return {0, 0};
    }
}

// The node's key from its parts and its operands' keys. Equal nodes, equal keys; the other
// way is same_node's.
template <class N> void set_key(N& e)
{
    const SqlType t = e.get_type();
    KeyHash h;
    h.add(uint64_t(e.get_kind()) | uint64_t(t.id) << 8 | uint64_t(t.elem) << 24 | uint64_t(e.get_negated()) << 40
          | uint64_t(e.get_flag()) << 41);
    h.add(uint64_t(uint32_t(t.mod)) | uint64_t(e.get_coll()) << 32 | uint64_t(t.coll) << 48);
    if (e.get_kind() == BK::constant) {
        const auto s = format(e.get_val());
        h.add(s ? 1 : 0);
        if (s) h.add(std::string_view(*s));
    }
    else if (e.get_kind() == BK::json_expr) {
        h.add(std::string_view(e.get_jspec()->key));
    }
    else {
        const auto [a, b] = key_payload(e);
        h.add(uint64_t(a));
        if (b) h.add(uint64_t(b));
    }
    for (const auto& a: e.get_args()) h.add(a ? a->get_key() : 0);
    if (const auto& l = e.get_lhs()) {
        h.add('l');
        h.add(l->get_key());
    }
    for (const auto& a: e.get_items()) {
        h.add('i');
        h.add(a->get_key());
    }
    if (const auto& x = e.get_else()) {
        h.add('e');
        h.add(x->get_key());
    }
    e.set_key(h.get());
}

template <class N> void key_text(const N& e, std::string& k)
{
    const SqlType t = e.get_type();
    auto tagged = [&](char tag, int64_t v) {
        k += tag;
        put_int(k, v);
    };
    put_int(k, int(e.get_kind()));
    tagged(':', int(t.id));
    tagged(':', int(t.elem));
    k += ':';
    switch (e.get_kind()) {
        case BK::constant:
            if (const auto s = format(e.get_val())) {
                // Its length first: a text of any characters.
                put_int(k, int64_t(s->size()));
                k += '\'';
                k += *s;
                k += '\'';
            }
            else {
                k += "null";
            }
            break;
        case BK::json_expr:
            k += 'j';
            k += e.get_jspec()->key;
            break;
        case BK::exists: case BK::scalar_sub: case BK::in_sub: case BK::array_sub:
            k += std::format("s{}", node_id(e.get_sub()));
            break;
        default: {
            const auto [a, b] = key_payload(e);
            tagged('$', a);
            tagged('.', b);
        }
    }
    if (e.get_negated()) k += '!';
    if (e.get_flag()) k += '#';
    tagged('m', t.mod);
    tagged('c', e.get_coll());   // G15
    tagged('.', t.coll);
    if (e.get_key() & OwnKey) tagged('@', int64_t(e.get_key() & ~OwnKey));
    k += '(';
    for (const auto& a: e.get_args()) {
        if (a) key_text(*a, k);
        else k += '_';
        k += ',';
    }
    if (const auto& l = e.get_lhs()) {
        k += 'l';
        key_text(*l, k);
    }
    for (const auto& a: e.get_items()) {
        k += 'i';
        key_text(*a, k);
    }
    if (const auto& x = e.get_else()) {
        k += 'e';
        key_text(*x, k);
    }
    k += ')';
}

template <class N> std::string key_text(const N& e)
{
    std::string k;
    key_text(e, k);
    return k;
}

template <class N> bool same_node(const N& a, const N& b)
{
    return a.get_key() == b.get_key() && (&a == &b || key_text(a) == key_text(b));
}

template <ScalarHandle E> E with_columns(const E& e, const std::function<E (const E&)>& f)
{
    if (!e) {
        return e;
    }
    if (e->get_kind() == BK::column) {
        return f(e);
    }
    auto c = clone(e);
    map_args(c, row_args(*c), [&](const E& a) { return with_columns(a, f); });
    c->set_lhs(with_columns(c->get_lhs(), f));
    if (!c->get_items().empty()) {
        std::vector<E> items = c->get_items();
        for (auto& a: items) a = with_columns(a, f);
        c->set_items(std::move(items));
    }
    c->set_else(with_columns(c->get_else(), f));
    set_key(*c);
    return c;
}

template <ScalarHandle E> E remap(const E& e, const std::vector<int>& map)
{
    return with_columns<E>(e, [&](const E& column) {
        auto c = clone(column);
        c->set_index(map[size_t(c->get_index())]);
        set_key(*c);
        return c;
    });
}

template <class N> void slots_of(const N& e, std::vector<int>& out)
{
    if (e.get_kind() == BK::column) {
        out.push_back(e.get_index());
    }
    for (size_t i = 0; i < row_args(e); i++) {
        if (e.get_args()[i]) slots_of(*e.get_args()[i], out);
    }
    if (e.get_lhs()) slots_of(*e.get_lhs(), out);
    for (const auto& a: e.get_items()) slots_of(*a, out);
    if (e.get_else()) slots_of(*e.get_else(), out);
}

template <ScalarHandle E> void conjuncts_of(const E& e, std::vector<E>& out)
{
    if (e->get_kind() == BK::call && e->get_fn() == Fn::and_) {
        conjuncts_of<E>(e->get_args()[0], out);
        conjuncts_of<E>(e->get_args()[1], out);
    }
    else {
        out.push_back(e);
    }
}

namespace binder_impl {

template <class N> CollState coll_state(const N& e)
{
    switch (e.get_coll_how()) {
        case CollExplicit: return {e.get_type().coll, CollExplicit, 0, e.get_coll_pos(), 0};
        case CollConflict: return {e.get_coll_a(), CollConflict, e.get_coll_b(), e.get_coll_pos(), e.get_coll_pos2()};
        case CollClash: return {e.get_coll_a(), CollClash, e.get_coll_b(), e.get_coll_pos(), e.get_coll_pos2()};
        default: break;
    }
    if (collatable(e.get_type()) && e.get_type().id != TypeId::unknown) return {e.get_type().coll, CollImplicit, 0, e.get_coll_pos(), 0};
    return {};
}

// The node's collations from its inputs (a leaf's are its type's); true: changed.
template <class N> bool derive_coll(N& e)
{
    if (e.get_coll_set()) return false;
    switch (e.get_kind()) {
        case BK::constant: case BK::column: case BK::outer: case BK::param: case BK::agg: case BK::window:
        case BK::srf: case BK::exists: case BK::scalar_sub: case BK::array_sub: case BK::dl:
            return false;
        default: break;
    }
    CollState loc;
    for (const auto& a: e.get_args()) {
        if (a) coll_merge(loc, coll_state(*a));
    }
    if (e.get_lhs()) coll_merge(loc, coll_state(*e.get_lhs()));
    // A row value's items (in_sub's) are compared each with its own column: not merged.
    if (e.get_else()) coll_merge(loc, coll_state(*e.get_else()));
    const auto before = std::tuple(e.get_coll(), e.get_type().coll, e.get_coll_how(), e.get_coll_a(), e.get_coll_b());
    e.set_coll(loc.how == CollConflict ? CollIndeterminate : loc.coll);
    e.set_coll_ab(0, 0);
    e.set_coll_how(0);
    if (loc.how == CollClash || loc.how == CollConflict) {
        e.set_coll_ab(loc.coll, loc.coll2);
        e.set_coll_pos(loc.pos);
        e.set_coll_pos2(loc.pos2);
    }
    else if (loc.how == CollExplicit) {
        e.set_coll_pos(loc.pos);
    }
    if (collatable(e.get_type())) {
        if (loc.how != 0) {
            e.set_type_coll(loc.how == CollConflict ? CollIndeterminate : loc.coll);
            e.set_coll_how(loc.how == CollImplicit ? 0 : loc.how);
        }
    }
    else if (loc.how == CollClash) {
        e.set_coll_how(CollClash);
    }
    return before != std::tuple(e.get_coll(), e.get_type().coll, e.get_coll_how(), e.get_coll_a(), e.get_coll_b());
}

template <ScalarHandle E> E and_all(const std::vector<E>& cs)
{
    auto both = [](const E& x, const E& y) -> E {
        auto a = new_scalar_like(x, BK::call, SqlType{TypeId::boolean});
        a->set_fn(Fn::and_);
        a->set_args({x, y});
        derive_coll(*a);
        set_key(*a);
        return a;
    };
    if (cs.size() > LongChain) {
        // (not as deep as the conditions are many)
        auto part = [&](auto& self, size_t lo, size_t hi) -> E {
            if (hi - lo == 1) return cs[lo];
            const size_t mid = (lo + hi) / 2;
            const E x = self(self, lo, mid);
            return both(x, self(self, mid, hi));
        };
        return part(part, 0, cs.size());
    }
    E r;
    for (const auto& c: cs) r = r ? both(r, c) : c;
    return r;
}

// Whether a statement may compute it as often as it likes: the value is the same, and nothing else comes of it. No
// subquery is, for what it costs.
template <ScalarHandle E> bool steady_in(const E& e)
{
    switch (e->get_kind()) {
        case BK::exists: case BK::scalar_sub: case BK::in_sub: case BK::array_sub: case BK::srf: case BK::agg: case BK::window: return false;
        case BK::call:
            switch (e->get_fn()) {
                case Fn::random: case Fn::uuid_random: case Fn::uuidv7: case Fn::array_shuffle: case Fn::array_sample: case Fn::advisory:
                case Fn::nextval: case Fn::currval: case Fn::lastval: case Fn::setval: case Fn::seq_last_value: case Fn::set_config:
                case Fn::relation_size: case Fn::database_size: case Fn::notify: case Fn::export_snapshot: case Fn::trigger_depth:
                case Fn::sleep: case Fn::cancel_backend: case Fn::reload_conf: case Fn::terminate_backend: case Fn::change_group: case Fn::compare_copies: case Fn::move_in_group: case Fn::reeve:
                case Fn::in_recovery: case Fn::wal_place:
                    return false;
                case Fn::user:
                    if (!e->get_ufn() || e->get_ufn()->volatility == 'v') return false;
                    break;
                default: break;
            }
            break;
        default: break;
    }
    const auto all = [](const auto& xs) { return std::ranges::all_of(xs, [](const E& x) { return !x || steady_in(x); }); };
    return all(e->get_args()) && all(e->get_items()) && (!e->get_lhs() || steady_in(e->get_lhs())) && (!e->get_else() || steady_in(e->get_else()));
}

template <ScalarHandle E> bool immutable_in(const E& e, StoreAccess* inline_st, int depth)
{
    if (e->get_kind() == BK::call) {
        switch (e->get_fn()) {
            case Fn::now_fn: case Fn::stmt_now: case Fn::random: case Fn::uuid_random: case Fn::uuidv7:
            case Fn::array_shuffle: case Fn::array_sample: case Fn::advisory:
            case Fn::nextval: case Fn::currval: case Fn::lastval:
            case Fn::setval: case Fn::seq_last_value: case Fn::current_setting: case Fn::set_config: case Fn::session_fact:
            case Fn::relation_size: case Fn::database_size: case Fn::to_reg: case Fn::format_type:
            case Fn::get_userbyid: case Fn::table_is_visible: case Fn::type_is_visible: case Fn::object_visible:
            case Fn::reeve: case Fn::notify: case Fn::backend_pid: case Fn::export_snapshot: case Fn::trigger_depth: case Fn::sleep: case Fn::cancel_backend: case Fn::reload_conf:
            case Fn::terminate_backend: case Fn::change_group: case Fn::compare_copies: case Fn::move_in_group: case Fn::to_timestamp_fmt: case Fn::to_date_fmt: case Fn::age: case Fn::xid_age: case Fn::in_recovery: case Fn::wal_place:
                return false;
            case Fn::reg_in:   // 's'::regclass: a constant (PostgreSQL's is one from its parse on)
                if (!std::ranges::all_of(e->get_args(), [](const E& x) { return !x || x->get_kind() == BK::constant; })) return false;
                break;
            case Fn::user:
                if (!e->get_ufn()) return false;
                if (e->get_ufn()->volatility != 'i' && !(inline_st && inlined_immutable(*inline_st, *e->get_ufn(), depth))) return false;
                break;
            case Fn::ts_fn:   // FTS4: the forms of the session's configuration are stable
                if (e->get_args().empty() || e->get_args()[0]->get_kind() != BK::constant || !tsearch::immutable(int(e->get_args()[0]->get_val().i))) return false;
                break;
            default: break;
        }
    }
    if (e->get_kind() == BK::cast && !e->get_args().empty()) {
        // A date's or a time's text in or out (the session's DateStyle, TimeZone): stable.
        const TypeId from = e->get_args()[0]->get_type().id, to = e->get_type().id;
        const auto dt = [](TypeId t) { return is_datetime(t) || t == TypeId::interval; };
        if ((dt(to) && is_string(from)) || (dt(from) && is_string(to)) || (from == TypeId::timestamptz) != (to == TypeId::timestamptz)) {
            if (dt(from) || dt(to)) return false;
        }
    }
    if (e->get_kind() == BK::exists || e->get_kind() == BK::scalar_sub || e->get_kind() == BK::in_sub || e->get_kind() == BK::array_sub || e->get_kind() == BK::srf) return false;
    for (const auto& a: e->get_args()) {
        if (a && !immutable_in(a, inline_st, depth)) return false;
    }
    if (e->get_else() && !immutable_in(e->get_else(), inline_st, depth)) return false;
    for (const auto& a: e->get_items()) {
        if (a && !immutable_in(a, inline_st, depth)) return false;
    }
    return true;
}

}   // namespace binder_impl

}   // namespace memoria::sql
