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

#include "services.hpp"

#include "../catalog/catalog.hpp"

#include <memoria/sql/binary_codec.hpp>
#include <memoria/sql/errors.hpp>
#include <memoria/sql/service_peer.hpp>

#include <algorithm>
#include <array>
#include <cstring>
#include <format>

namespace memoria::sql {

namespace {

// What comes from outside becomes the text of an error, that goes to clients, into tables and into a log: UTF-8
// without a zero byte (each byte that is not is U+FFFD), and of a length that a person reads.
std::string from_outside(std::string s)
{
    constexpr size_t Most = 2000;
    const bool cut = s.size() > Most;
    if (cut) {
        size_t n = Most;
        while (n > Most - 4 && (static_cast<unsigned char>(s[n]) & 0xC0) == 0x80) n--;
        s.resize(n);
    }
    if (!verify_utf8(s)) {
        std::string good;
        for (size_t i = 0; i < s.size();) {
            const auto c = static_cast<unsigned char>(s[i]);
            const size_t n = c < 0x80 ? 1 : c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4;
            const auto one = std::string_view(s).substr(i, n);
            if (one.size() == n && verify_utf8(one)) {
                good += one;
                i += n;
            }
            else {
                good += "\uFFFD";
                i++;
            }
        }
        s = std::move(good);
    }
    if (cut) s += " ..";
    return s;
}

}

Unexpected service_unavailable(std::string message) { return reeve::raised("unavailable", from_outside(std::move(message)), {}); }
Unexpected service_failed(std::string message) { return reeve::raised("service_error", from_outside(std::move(message)), {}); }
Unexpected service_no_answer(std::string message) { return reeve::raised("no_answer", from_outside(std::move(message)), {}); }

}

namespace memoria::sql::reeve {

namespace {

constexpr std::string_view NoInterface = "ALTER SERVER .. OPTIONS (SET interface '..') says which one it has";

std::string address_of(const ForeignServer& s)
{
    const auto* a = s.option("address");
    return a ? *a : std::string();
}

// Whether the service has said, or it is sure, that the call has done nothing.
bool nothing_done(const Error& e, const service::Method& m, const service::Description& d)
{
    const auto kind = error_kind(e);
    if (kind == "unavailable" || kind == "service_error") return true;
    if (m.result.kind != service::Type::result || m.result.args[1].kind != service::Type::sum) return false;
    return std::ranges::contains(d.sums[size_t(m.result.args[1].of)].variants, kind, &service::Variant::name);
}

// What `fail` was given beside the message.
Expected<Val> error_data(const Error& e)
{
    LOGOS_TRY(const auto v, error_value(e));
    const auto& d = v.as<DocO>();
    const int k = d.shape->find("data");
    return k >= 0 ? d.v[size_t(k)] : Val();
}

}

Expected<const service::Method*> method_of(const ForeignServer& s, const service::Interface& i, std::string_view name)
{
    if (const auto* m = i.method(name)) return m;
    std::vector<std::string> all;
    for (const auto& m: i.methods) all.push_back(m.name);
    const auto near = nearest(name, all);
    std::string list;
    for (const auto& n: all) list += (list.empty() ? "" : ", ") + n;
    return fail("42883", std::format("the service `{}` has no method `{}`", s.name, name), near.empty() ? std::format("`{}` has {}", i.name, list) : std::format("is `{}` meant?", near));
}

Expected<Val> argument_of(const std::string& service, const std::string& fn, std::vector<Val> args)
{
    if (args.size() > 1) return fail("42883", std::format("`{}.{}` takes one document, {} arguments given", service, fn, args.size()), std::format("`{}.{}(@{{name: value}})`", service, fn));
    return args.empty() ? Val() : std::move(args[0]);
}

Expected<ServiceDescriptionP> ask_description(Session& session, Ctx& ctx, const ForeignServer& s)
{
    const auto* interface = s.option("interface");
    if (!interface) return fail("HV00B", std::format("the server `{}` has no interface", s.name), NoInterface);
    LOGOS_TRY(const auto peer, session.service_peer(s));
    auto image = [&] {
        const Outside outside(session, s.name);
        return peer->describe(*interface, {ctx.interrupt, ctx.deadline, {}});
    }();
    if (!image) {
        LOGOS_TRY_VOID(ctx.poll_interrupt());
        return Unexpected(std::move(image.error()));
    }
    return service_description(std::string(image->begin(), image->end()), *interface);
}

Expected<Val> call_service(Run& by, const std::string& name, const std::string& fn, std::vector<Val> args)
{
    auto& session = by.session();
    LOGOS_TRY(auto server, session.service(name));
    LOGOS_TRY(const auto argument, argument_of(name, fn, std::move(args)));
    const auto ask = [&]() -> Expected<void> {
        LOGOS_TRY_VOID(by.end_transaction());
        LOGOS_TRY(auto d, ask_description(session, by.ctx(), *server));
        auto x = std::make_shared<ForeignServer>(*server);
        x->described = d;
        LOGOS_TRY_VOID(by.keep_description(*server, std::move(d)));
        server = std::move(x);
        return {};
    };
    bool kept = server->interface() != nullptr;    // what it said of itself was asked for earlier
    if (!kept) { LOGOS_TRY_VOID(ask()); }
    // Once more when the service has become another one, and one time for that it does so while it is asked.
    for (int asked = 0;; asked++) {
        const auto& interface = *server->interface();
        const service::Method* method = nullptr;
        auto command = [&]() -> Expected<std::vector<uint8_t>> {
            LOGOS_TRY(method, method_of(*server, interface, fn));
            if (!method->inputs.empty() || !method->outputs.empty()) return fail("0A000", std::format("`{}.{}` has streams, and calls with streams are not built yet", name, fn));
            return Wire(*server->described->read, name, *method).command(argument);
        }();
        if (!command) {
            // Nothing goes to the service, so it cannot say that it has the method by now, or the field.
            if (!std::exchange(kept, false) || sqlstate(command.error()) == "54000") return Unexpected(std::move(command.error()));
            const auto before = server->described->digest;
            auto again = ask();
            if (!again && sqlstate(again.error()) == "57014") return Unexpected(std::move(again.error()));
            if (!again || server->described->digest == before) return Unexpected(std::move(command.error()));
            continue;
        }
        kept = false;
        const Wire wire(*server->described->read, name, *method);
        LOGOS_TRY(const auto peer, session.service_peer(*server));
        LOGOS_TRY_VOID(by.end_transaction());      // nothing of the database is held while it waits
        auto answer = [&] {
            const Outside outside(session, name);
            return peer->call(interface.name, server->described->digest, *command, {by.ctx().interrupt, by.ctx().deadline, by.action ? by.action->key : std::string()});
        }();
        if (answer && !*answer) {
            if (asked == 2) return service_unavailable(std::format("{}.{}: the service says something else of itself each time that it is asked ({})", name, fn, address_of(*server)));
            LOGOS_TRY_VOID(ask());
            continue;
        }
        auto value = answer ? wire.answer(**answer) : Expected<Val>(Unexpected(std::move(answer.error())));
        if (by.action) {
            if (value) by.action->answered = true;
            else if (!nothing_done(value.error(), *method, *server->described->read)) by.action->unsure = true;
        }
        if (!answer) { LOGOS_TRY_VOID(by.ctx().poll_interrupt()); }     // it was this that ended the wait
        if (!value && !has_sqlstate(value.error())) return raised("no_answer", std::format("{}.{}: {} ({})", name, fn, value.error().message(), address_of(*server)), {});
        return value;
    }
}

Stubbed call_stub(Run& by, const std::string& name, const std::string& fn, const Val& with, std::vector<Val> args)
{
    const auto server = by.ctx().st->catalog().server(name);
    auto run = [&](std::vector<Val> given) -> Expected<Val> {
        // A method without parameters is stubbed as it is called, `fn close() { .. }`.
        const auto& stub = with.as<FnO>();
        if (given.size() == 1 && stub.program->codes[size_t(stub.code)].params == 0 && (given[0].null() || (given[0].is(VT::doc) && given[0].as<DocO>().v.empty()))) given.clear();
        LOGOS_TRY(auto v, by.apply(with, std::move(given)));
        if (v.is(VT::relation)) return by.rows(v);
        return v;
    };
    if (!server || !server->interface()) return {run(std::move(args))};
    auto method = method_of(*server, *server->interface(), fn);
    if (!method) return {Unexpected(std::move(method.error())), true};
    const auto& d = *server->described->read;
    const Wire wire(d, name, **method);
    // As the service would get it; a call with a document that does not fit fails as a service's.
    auto given = [&]() -> Expected<Val> {
        LOGOS_TRY(const auto argument, argument_of(name, fn, std::move(args)));
        LOGOS_TRY(const auto command, wire.command(argument));
        return wire.argument(command);
    }();
    if (!given) return {Unexpected(std::move(given.error()))};
    auto v = run({std::move(*given)});
    if (v) {
        auto reply = wire.reply(*v);
        if (!reply) return {Unexpected(std::move(reply.error())), true};
        return {wire.answer(*reply)};
    }
    // What it fails with has to be something that the service, or the way to it, can say.
    static constexpr std::array Ways{"unavailable", "no_answer", "bad_answer"};
    const auto kind = error_kind(v.error());
    if (sqlstate(v.error()) != "P0001" || std::ranges::contains(Ways, kind)) return {std::move(v)};
    if (!wire.refuses()) {
        if (kind == "service_error") return {std::move(v)};
        return {fail("42704", std::format("`{}.{}` has no error `{}`: its interface says that it gives no `Err`", name, fn, kind), "`fail(\"service_error\", ..)` is what a call gives when the service itself fails"), true};
    }
    auto data = error_data(v.error());
    if (!data) return {Unexpected(std::move(data.error()))};
    const bool sum = (*method)->result.args[1].kind == service::Type::sum;
    if (sum ? kind == "service_error" : kind == "service_error" && data->null()) return {std::move(v)};
    if (!sum && kind != "service_error") {
        return {fail("42704", std::format("`{}.{}` has no error `{}`", name, fn, kind), std::format("its `Err` is {}, and comes as `service_error`: `fail(\"service_error\", \"..\", ..)`", d.shown((*method)->result.args[1]))), true};
    }
    auto reply = wire.refusal(kind, *data);
    if (!reply) return {Unexpected(std::move(reply.error())), true};
    return {wire.answer(*reply)};
}

}
