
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
#pragma once

// The services of acme.logos, as the tests have them: a command's document in, a reply's out. In the
// process (tests/unit/sql_reeve_services_test.cpp) and over HRPC (tests/msqld/service.cpp).

#include "acme_client.hpp"

#include <logos/writ/clone.hpp>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace acme::service {

namespace lw = logos::writ;
using Bytes = std::vector<uint8_t>;

template <class T>
T must(logos::expected<T> r)
{
    if (!r) {
        std::fprintf(stderr, "acme: a document cannot be made\n");
        std::abort();
    }
    if constexpr (!std::is_void_v<T>) return std::move(*r);
}

// A document with this root, as bytes.
inline Bytes image(lw::WritCtr& doc, lw::AnyVal root)
{
    doc.set_root(root);
    const auto packed = must(lw::compactify(doc));
    return Bytes(packed.blob_data(), packed.blob_data() + packed.blob_size());
}
template <class T>
Bytes reply(lw::WritCtr& doc, const T& v) { return image(doc, must(logos::idl::Wire<T>::make(doc.holder(), v))); }
inline lw::WritCtr document() { return must(lw::WritCtr::make(1024)); }

inline Bytes pay(lw::WritCtr& doc, const acme::Bank__pay& c)
{
    using R = std::expected<acme::Outcome, acme::Refusal>;
    if (c.cents() > 1000) {
        auto no = must(acme::NoMoney::make(doc));
        must(no.set_message("only 10.00 there"));
        must(no.set_short_of(c.cents() - 1000));
        return reply<R>(doc, std::unexpected(acme::Refusal(no)));
    }
    if (c.account() == "closed") return reply<R>(doc, std::unexpected(acme::Refusal(must(acme::Closed::make(doc)))));
    if (c.cents() == 0) {
        auto l = must(acme::Later::make(doc));
        must(l.set_days(30));
        return reply<R>(doc, acme::Outcome(l));
    }
    auto p = must(acme::Paid::make(doc));
    must(p.set_receipt("r-" + std::string(c.account())));
    must(p.set_cents(c.cents()));
    return reply<R>(doc, acme::Outcome(p));
}

// None: no command of these interfaces.
inline std::optional<Bytes> answer(std::span<const uint8_t> command)
{
    const auto cmd = must(logos::idl::document_of(command));
    const auto root = cmd.root_object();
    auto doc = document();
    if (const auto c = acme::Bank__pay::view(root)) return pay(doc, *c);
    if (const auto c = acme::Bank__balance::view(root)) {
        using R = std::expected<int64_t, std::string_view>;
        return reply<R>(doc, c->account() == "none" ? R(std::unexpected(std::string_view("no such account"))) : R(int64_t(c->account().size()) * 10'000'000'000));
    }
    if (const auto c = acme::Bank__order::view(root)) {
        const auto o = c->order();
        int64_t cents = 0;
        for (size_t i = 0; i < o.items().size(); i++) cents += o.items()[i].qty() * o.items()[i].parts() * 100;
        auto p = must(acme::Paid::make(doc));
        must(p.set_receipt(std::string(o.items()[0].sku()) + "/" + std::to_string(o.id_())));
        must(p.set_cents(cents));
        return reply(doc, acme::Outcome(p));
    }
    if (acme::Bank__close::view(root)) return image(doc, {});
    if (const auto c = acme::Kinds__numbers::view(root)) {
        const double all = double(c->a()) + c->b() + c->c() + double(c->d()) + c->e() + c->f() + c->g() + double(c->h()) + double(c->x()) + c->y();
        return reply(doc, c->yes() ? all : -all);
    }
    if (const auto c = acme::Kinds__texts::view(root)) {
        Bytes b(c->b().begin(), c->b().end());
        for (const char x: std::string(c->s()) + "|" + std::string(c->own())) b.push_back(uint8_t(x));
        return reply(doc, std::span<const uint8_t>(b));
    }
    if (const auto c = acme::Kinds__lists::view(root)) {
        auto r = must(logos::idl::Seq<int64_t>::make(doc));
        for (size_t i = 0; i < c->xs().size(); i++) must(r.push_back(c->xs()[i] + c->names().get("add").value_or(0)));
        if (c->may()) must(r.push_back(*c->may()));
        return reply(doc, r);
    }
    if (const auto c = acme::Kinds__options::view(root)) return reply(doc, c->o());
    if (const auto c = acme::Kinds__echo::view(root)) return reply(doc, c->any());
    if (acme::Kinds__big::view(root)) return reply(doc, uint64_t(UINT64_MAX));
    return std::nullopt;
}

// Message `n` of `Talk.tell`.
inline Bytes part(int64_t n, std::string_view text)
{
    auto doc = document();
    auto p = must(acme::Part::make(doc));
    must(p.set_n(n));
    must(p.set_text(text));
    return reply(doc, p);
}
inline Bytes used(int64_t parts)
{
    auto doc = document();
    auto u = must(acme::Used::make(doc));
    must(u.set_parts(parts));
    must(u.set_cents(parts * 2));
    return reply(doc, std::expected<acme::Used, acme::Refusal>(u));
}
inline Bytes no_money(std::string_view message, int64_t short_of)
{
    auto doc = document();
    auto no = must(acme::NoMoney::make(doc));
    must(no.set_message(message));
    must(no.set_short_of(short_of));
    return reply(doc, std::expected<acme::Used, acme::Refusal>(std::unexpected(acme::Refusal(no))));
}

// The interface Talk. `put(image)`: a message out, false when nobody takes it any more; `take(k)`: the next one of its
// `In<T>` number k, an optional in an expected. None: no command of it, or one of the two has ended the call.
template <class Put, class Take>
std::optional<Bytes> talk(std::span<const uint8_t> command, Put&& put, Take&& take)
{
    const auto cmd = must(logos::idl::document_of(command));
    const auto root = cmd.root_object();
    auto doc = document();
    bool broken = false;
    const auto each = [&](size_t k, auto&& f) {
        for (;;) {
            auto m = take(k);
            if (!m) {
                broken = true;
                return;
            }
            if (!*m) return;
            const auto one = must(logos::idl::document_of(std::span<const uint8_t>(**m)));
            if (!f(one.root_object())) return;
        }
    };
    if (const auto c = acme::Talk__tell::view(root)) {
        for (int64_t i = 0; i < c->n(); i++) if (!put(part(i, c->how()))) return std::nullopt;
        return c->how() == "poor" ? no_money("no more money", c->n()) : used(c->n());
    }
    if (const auto c = acme::Talk__add::view(root)) {
        using R = std::expected<int64_t, std::string_view>;
        int64_t sum = 0;
        each(0, [&](const lw::Object& o) {
            const auto i = acme::Item::view(o);
            if (i) sum += int64_t(i->qty()) * i->parts();
            return bool(i);
        });
        if (broken) return std::nullopt;
        return reply<R>(doc, c->how() == "none" ? R(std::unexpected(std::string_view("nothing is added"))) : R(sum));
    }
    if (const auto c = acme::Talk__each::view(root)) {
        bool left = false;
        each(0, [&](const lw::Object& o) {
            auto to = document();
            const int64_t x = o.as_i64().value_or(-1);
            return !(left = !put(x ? image(to, must(lw::make_i64_in(to.arena(), x * c->by()))) : image(to, {})));
        });
        if (broken || left) return std::nullopt;
        return image(doc, {});
    }
    if (acme::Talk__mix::view(root)) {
        std::string all[2];
        for (size_t k = 0; k < 2; k++) {
            each(k, [&](const lw::Object& o) {
                all[k] += (all[k].empty() ? "" : ",") + std::string(o.as_str().value_or("?"));
                return true;
            });
        }
        if (broken) return std::nullopt;
        return reply(doc, std::string_view(all[0] + "|" + all[1]));
    }
    return std::nullopt;
}

}
