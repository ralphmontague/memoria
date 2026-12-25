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

namespace memoria::sql {

// An integer's decimal digits appended (set_key's; std::format's cost several hundred
// instructions a field, and a prepare keys every node the binder makes).
inline void put_int(std::string& k, int64_t v)
{
    char buf[24];
    k.append(buf, std::to_chars(buf, buf + sizeof buf, v).ptr);
}

// The node's key: its kind, type, payload, flags, collations and its operands' keys, as
// text (equal keys, equal nodes).
template <class N> void set_key(N& e)
{
    size_t n = 32;
    for (const auto& a: e.get_args()) n += (a ? a->get_key().size() : 1) + 1;
    if (e.get_lhs()) n += e.get_lhs()->get_key().size() + 1;
    for (const auto& a: e.get_items()) n += a->get_key().size() + 1;
    if (e.get_else()) n += e.get_else()->get_key().size() + 1;
    std::string k;
    k.reserve(n);
    put_int(k, int(e.get_kind()));
    k += ':';
    put_int(k, int(e.get_type().id));
    k += ':';
    put_int(k, int(e.get_type().elem));
    k += ':';
    auto tagged = [&](char tag, int64_t v) {
        k += tag;
        put_int(k, v);
    };
    switch (e.get_kind()) {
        case BK::constant: {
            auto t = format(e.get_val());
            if (t) {
                k += '\'';
                k += *t;
                k += '\'';
            }
            else {
                k += "null";
            }
            break;
        }
        case BK::column: tagged('$', e.get_index()); break;
        case BK::outer: tagged('o', e.get_index()); break;
        case BK::param: tagged('p', e.get_index()); break;
        case BK::agg: tagged('a', e.get_index()); break;
        case BK::window: tagged('w', e.get_index()); break;
        case BK::srf: tagged('r', e.get_index()); break;
        case BK::json_expr:
            k += 'j';
            k += e.get_jspec()->key;
            break;
        case BK::call: tagged('f', int(e.get_fn())); break;
        case BK::any_array:
            tagged('f', int(e.get_fn()));
            tagged('m', e.get_index());
            break;
        case BK::exists: case BK::scalar_sub: case BK::in_sub: case BK::array_sub:
            k += std::format("s{}", node_id(e.get_sub()));
            break;
        default: break;
    }
    if (e.get_negated()) k += '!';
    if (e.get_flag()) k += '#';
    put_int(k, e.get_type().mod);
    k += '(';
    if (e.get_coll() || e.get_type().coll) {   // G15
        tagged('c', e.get_coll());
        tagged('.', e.get_type().coll);
    }
    for (const auto& a: e.get_args()) {
        if (a) k += a->get_key();
        else k += '_';
        k += ',';
    }
    if (e.get_lhs()) {
        k += 'l';
        k += e.get_lhs()->get_key();
    }
    for (const auto& a: e.get_items()) {
        k += 'i';
        k += a->get_key();
    }
    if (e.get_else()) {
        k += 'e';
        k += e.get_else()->get_key();
    }
    k += ')';
    e.set_key(std::move(k));
}

template <ScalarHandle E> E remap(const E& e, const std::vector<int>& map)
{
    if (!e) {
        return e;
    }
    auto c = clone(e);
    if (c->get_kind() == BK::column) {
        c->set_index(map[size_t(c->get_index())]);
    }
    map_args(c, row_args(*c), [&](const E& a) { return remap(a, map); });
    c->set_lhs(remap(c->get_lhs(), map));
    if (!c->get_items().empty()) {
        std::vector<E> items = c->get_items();
        for (auto& a: items) a = remap(a, map);
        c->set_items(std::move(items));
    }
    c->set_else(remap(c->get_else(), map));
    set_key(*c);
    return c;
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
    E r;
    for (const auto& c: cs) {
        if (!r) {
            r = c;
            continue;
        }
        auto a = new_scalar_like(r, BK::call, SqlType{TypeId::boolean});
        a->set_fn(Fn::and_);
        a->set_args({r, c});
        derive_coll(*a);
        set_key(*a);
        r = std::move(a);
    }
    return r;
}

template <ScalarHandle E> bool immutable_in(const E& e, StoreAccess* inline_st, int depth)
{
    if (e->get_kind() == BK::call) {
        switch (e->get_fn()) {
            case Fn::now_fn: case Fn::stmt_now: case Fn::random: case Fn::uuid_random: case Fn::uuidv7:
            case Fn::array_shuffle: case Fn::array_sample: case Fn::advisory:
            case Fn::nextval: case Fn::currval: case Fn::lastval:
            case Fn::setval: case Fn::seq_last_value: case Fn::current_setting: case Fn::set_config: case Fn::session_fact:
            case Fn::relation_size: case Fn::database_size: case Fn::reg_in: case Fn::to_reg: case Fn::format_type:
            case Fn::get_userbyid: case Fn::table_is_visible: case Fn::type_is_visible: case Fn::object_visible:
            case Fn::notify: case Fn::backend_pid: case Fn::export_snapshot: case Fn::trigger_depth: case Fn::sleep: case Fn::cancel_backend: case Fn::reload_conf:
            case Fn::terminate_backend: case Fn::to_timestamp_fmt: case Fn::to_date_fmt: case Fn::age: case Fn::xid_age:
                return false;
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
