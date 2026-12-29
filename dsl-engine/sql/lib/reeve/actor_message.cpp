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

#include "actor_message.hpp"

#include <memoria/sql/dense_row.hpp>
#include <memoria/sql/errors.hpp>

#include <memoria/core/stack/stack.hpp>

#include <bit>
#include <format>
#include <span>
#include <utility>
#include <vector>

namespace memoria::sql::reeve {

using circuit::PackReader;
using circuit::PackWriter;

namespace {

void put_type(SqlType t, PackWriter& to)
{
    to.number(uint64_t(t.id));
    to.number(uint64_t(t.elem));
}
SqlType type_of(PackReader& from)
{
    SqlType t;
    t.id = TypeId(from.number());
    t.elem = TypeId(from.number());
    return t;
}
void put_shape(const Shape& s, PackWriter& to)
{
    to.number(s.names.size());
    for (const auto& n: s.names) to.text(n);
    to.byte(!s.types.empty());
    for (const auto& t: s.types) put_type(t, to);
}
ShapeP shape_of(PackReader& from)
{
    auto s = std::make_shared<Shape>();
    const size_t n = from.count();
    for (size_t i = 0; i < n && from.ok; i++) s->names.emplace_back(from.text());
    if (from.byte()) {
        for (size_t i = 0; i < n && from.ok; i++) s->types.push_back(type_of(from));
    }
    return s;
}

Unexpected damaged() { return sql_error("XX001", "a message of an actor cannot be read"); }

Unexpected too_deep() { return fail("54001", "a message has values nested too deeply"); }
// Of the stack in the heap that a value is written with. Its reader has four times as much, and a part of a value takes it no
// more than twice: what has been written can be read.
constexpr size_t WriteLimit = HeapStack::DefaultLimit / 4;

// What has no parts.
Expected<Val> one_value(VT t, PackReader& from)
{
    switch (t) {
        case VT::null: return Val();
        case VT::boolean: return Val::of(from.byte() != 0);
        case VT::integer: {
            const auto id = TypeId(from.number());
            return Val::of_int(int64_t(from.fixed()), id);
        }
        case VT::real: return Val::of(std::bit_cast<double>(from.fixed()));
        case VT::text: return Val::of_text(std::string(from.text()));
        case VT::scalar: {
            const SqlType type = type_of(from);
            const auto bytes = from.text();
            const std::string own(bytes);   // where words may stand
            Value v;
            LOGOS_TRY_VOID(dense::decode(std::span(&type, 1), {reinterpret_cast<const uint8_t*>(own.data()), own.size()}, std::span(&v, 1)));
            return scalar(v, type);
        }
        case VT::actor: return actor_value(std::string(from.text()));
        default: return damaged();
    }
}

Expected<Val> value(PackReader& from)
{
    struct Part {
        Val of;
        std::vector<Val>* parts;
        size_t left;
    };
    [[indeterminate]] HeapFrames<Part> in;
    for (;;) {
        const auto t = VT(from.byte());
        Val v;
        bool whole = false;
        if (t == VT::array) {
            auto* a = new ArrayO;
            v = Val::of(VT::array, a);
            a->elem = type_of(from);
            if (from.byte()) a->rows = shape_of(from);
            const size_t n = from.count();
            if (!in.push(std::move(v), &a->v, n)) return too_deep();
        }
        else if (t == VT::doc) {
            auto* d = new DocO;
            v = Val::of(VT::doc, d);
            d->shape = shape_of(from);
            if (!in.push(std::move(v), &d->v, d->shape->names.size())) return too_deep();
        }
        else {
            LOGOS_TRY(v, one_value(t, from));
            whole = true;
        }
        for (;; whole = true) {
            if (whole) {
                if (in.empty()) return v;
                in.top().parts->push_back(std::move(v));
                in.top().left--;
            }
            if (in.top().left && from.ok) break;
            v = std::move(in.top().of);
            in.pop();
            if (!v.is(VT::array)) continue;
            // The documents of one shape hold it once again.
            if (auto& a = v.as<ArrayO>(); a.rows) {
                for (auto& x: a.v) {
                    if (x.is(VT::doc) && x.as<DocO>().shape->names == a.rows->names) x.as<DocO>().shape = a.rows;
                }
            }
        }
    }
}

Expected<void> put_values(const std::vector<Val>& vs, PackWriter& to)
{
    to.number(vs.size());
    for (const auto& v: vs) { LOGOS_TRY_VOID(pack(v, to)); }
    return {};
}
Expected<std::vector<Val>> values(PackReader& from)
{
    std::vector<Val> r;
    for (size_t n = from.count(); n > 0 && from.ok; n--) {
        LOGOS_TRY(auto v, value(from));
        r.push_back(std::move(v));
    }
    return r;
}

Expected<void> put(const EventMessage& m, PackWriter& to)
{
    to.text(m.to);
    to.text(m.from);
    to.text(m.event);
    to.number(m.call);
    LOGOS_TRY_VOID(put_values(m.args, to));
    if (!m.kind.empty()) to.text(m.kind);      // the last thing of a message: those of before it have none
    return {};
}
Expected<EventMessage> event_message(PackReader& from)
{
    EventMessage m;
    m.to = from.text();
    m.from = from.text();
    m.event = from.text();
    m.call = from.number();
    LOGOS_TRY(m.args, values(from));
    if (from.more()) m.kind = from.text();
    return m;
}

template <class T>
Expected<T> whole(PackReader& from, T m)
{
    if (!from.ok || from.more()) return damaged();
    return m;
}

}

Val actor_value(std::string id)
{
    auto* a = new ActorO;
    a->id = std::move(id);
    return Val::of(VT::actor, a);
}

namespace {

// A value, or the head of one that has parts: those, then.
Expected<const std::vector<Val>*> pack_head(const Val& v, PackWriter& to)
{
    to.byte(uint8_t(v.is(VT::draft) ? VT::doc : v.type()));
    switch (v.type()) {
        case VT::null: return nullptr;
        case VT::boolean: to.byte(v.b()); return nullptr;
        case VT::integer:
            to.number(uint64_t(v.int_type()));
            to.fixed(uint64_t(v.i()));
            return nullptr;
        case VT::real: to.fixed(std::bit_cast<uint64_t>(v.d())); return nullptr;
        case VT::text: to.text(v.text()); return nullptr;
        case VT::scalar: {
            const auto& s = v.as<ScalarO>();
            put_type(s.type, to);
            std::vector<uint8_t> bytes;
            const SqlType type = s.type;
            LOGOS_TRY_VOID(catch_as_error([&] { dense::encode(std::span(&type, 1), std::span(&s.v, 1), bytes); }));
            to.text({reinterpret_cast<const char*>(bytes.data()), bytes.size()});
            return nullptr;
        }
        case VT::array: {
            const auto& a = v.as<ArrayO>();
            put_type(a.elem, to);
            to.byte(a.rows != nullptr);
            if (a.rows) put_shape(*a.rows, to);
            to.number(a.v.size());
            return &a.v;
        }
        case VT::doc: case VT::draft: {
            const auto& d = v.as<DocO>();
            put_shape(*d.shape, to);
            return &d.v;
        }
        case VT::actor: to.text(v.as<ActorO>().id); return nullptr;
        default: break;
    }
    return fail("42804", std::format("{} cannot be sent", kind_of(v)), v.is(VT::relation) ? "`rows(q)` makes an array of a query, and that can" : v.is(VT::stream) ? StreamHint : v.is(VT::object) ? ObjectHint : "");
}

}

Expected<void> pack(const Val& v, PackWriter& to)
{
    LOGOS_TRY(const auto* parts, pack_head(v, to));
    if (!parts) return {};
    [[indeterminate]] HeapFrames<std::span<const Val>> in(WriteLimit);     // what is still to be written
    if (!in.push(*parts)) return too_deep();
    while (!in.empty()) {
        auto& left = in.top();
        if (left.empty()) {
            in.pop();
            continue;
        }
        const Val& x = left.front();
        left = left.subspan(1);
        LOGOS_TRY(parts, pack_head(x, to));
        if (parts && !in.push(*parts)) return too_deep();
    }
    return {};
}

Expected<Val> unpack(PackReader& from)
{
    LOGOS_TRY(auto v, value(from));
    if (!from.ok) return damaged();
    return v;
}

Expected<std::vector<uint8_t>> message(const ToBody& m)
{
    PackWriter to;
    to.byte(uint8_t(m.index()));
    if (const auto* e = std::get_if<EventMessage>(&m)) { LOGOS_TRY_VOID(put(*e, to)); }
    else {
        const auto& x = std::get<EndedMessage>(m);
        to.number(x.id);
        to.number(x.tries);
        to.byte(uint8_t(x.ok | x.sure << 1));
        to.text(x.why);
    }
    return std::move(to.out);
}

Expected<ToBody> read_to_body(std::span<const uint8_t> bytes)
{
    PackReader from(bytes);
    switch (from.byte()) {
        case 0: {
            LOGOS_TRY(auto m, event_message(from));
            return whole<ToBody>(from, std::move(m));
        }
        case 1: {
            EndedMessage m;
            m.id = from.number();
            m.tries = from.number();
            const uint8_t how = from.byte();
            m.ok = how & 1;
            m.sure = how & 2;
            m.why = from.text();
            return whole<ToBody>(from, std::move(m));
        }
        default: return damaged();
    }
}

Expected<std::vector<uint8_t>> message(const FromBody& m)
{
    PackWriter to;
    to.byte(uint8_t(m.index()));
    if (const auto* s = std::get_if<SendMessage>(&m)) { LOGOS_TRY_VOID(put(s->what, to)); }
    else if (const auto* r = std::get_if<ReplyMessage>(&m)) {
        to.number(r->call);
        to.text(r->state);
        if (r->state.empty()) { LOGOS_TRY_VOID(pack(r->value, to)); }
        else for (const auto* s: {&r->what, &r->detail, &r->hint}) to.text(*s);
    }
    else if (const auto* t = std::get_if<TryMessage>(&m)) {
        to.number(t->id);
        to.number(t->tries);
        to.text(t->action);
        to.text(t->key);
        to.fixed(uint64_t(t->until));
        to.byte(t->once);
        LOGOS_TRY_VOID(put_values(t->args, to));
    }
    else if (const auto* c = std::get_if<CancelMessage>(&m)) to.number(c->id);
    else if (const auto* l = std::get_if<LostMessage>(&m)) {
        for (const auto* s: {&l->to, &l->event, &l->why}) to.text(*s);
        LOGOS_TRY_VOID(put_values(l->args, to));
    }
    else {
        const auto& q = std::get<QuestionMessage>(m);
        to.number(q.id);
        to.number(q.tries);
    }
    return std::move(to.out);
}

Expected<FromBody> read_from_body(std::span<const uint8_t> bytes)
{
    PackReader from(bytes);
    switch (from.byte()) {
        case 0: {
            LOGOS_TRY(auto m, event_message(from));
            return whole<FromBody>(from, SendMessage{std::move(m)});
        }
        case 1: {
            ReplyMessage m;
            m.call = from.number();
            m.state = from.text();
            if (m.state.empty()) { LOGOS_TRY(m.value, value(from)); }
            else for (auto* s: {&m.what, &m.detail, &m.hint}) *s = from.text();
            return whole<FromBody>(from, std::move(m));
        }
        case 2: {
            TryMessage m;
            m.id = from.number();
            m.tries = from.number();
            m.action = from.text();
            m.key = from.text();
            m.until = int64_t(from.fixed());
            m.once = from.byte();
            LOGOS_TRY(m.args, values(from));
            return whole<FromBody>(from, std::move(m));
        }
        case 3: {
            CancelMessage m;
            m.id = from.number();
            return whole<FromBody>(from, m);
        }
        case 4: {
            LostMessage m;
            for (auto* s: {&m.to, &m.event, &m.why}) *s = from.text();
            LOGOS_TRY(m.args, values(from));
            return whole<FromBody>(from, std::move(m));
        }
        case 5: {
            QuestionMessage m;
            m.id = from.number();
            m.tries = from.number();
            return whole<FromBody>(from, m);
        }
        default: return damaged();
    }
}

}
