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

#include "streams.hpp"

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

namespace {

ServiceCaller caller_of(Run& by) { return {by.ctx().interrupt, by.ctx().deadline, by.action ? by.action->key : std::string()}; }

// What came of a call, for the program. `unsure`: nobody knows what it has done.
Expected<Val> settled(Run& by, Expected<Val> v, bool answered, const std::string& who, const ForeignServer& s, const service::Method& m, bool& unsure)
{
    unsure = !v && !nothing_done(v.error(), m, *s.described->read);
    if (!answered) { LOGOS_TRY_VOID(by.ctx().poll_interrupt()); }     // it was this that ended the wait
    if (!v && !has_sqlstate(v.error())) return raised("no_answer", std::format("{}: {} ({})", who, v.error().message(), address_of(s)), {});
    return v;
}

// The messages of a service, while its call goes on.
class Coming final: public StreamSource {
public:
    Coming(std::shared_ptr<const ForeignServer> server, const service::Method& m, std::shared_ptr<ServiceStream> from):
        server_(std::move(server)), method_(m), wire_(*server_->described->read, server_->name, m), from_(std::move(from)) {}

    Expected<std::optional<Val>> next(Run& by) override
    {
        auto m = [&] {
            const Outside outside(by.session(), server_->name, !from_->ready());
            return from_->next(caller_of(by));
        }();
        const std::string who = server_->name + "." + method_.name;
        if (m && *m) {
            bytes += std::max<size_t>((*m)->size(), 64);
            auto v = settled(by, wire_.message(**m, n_++, shapes_), true, who, *server_, method_, unsure_);
            if (!v) return Unexpected(std::move(v.error()));
            return std::optional(std::move(*v));
        }
        LOGOS_TRY(result_, settled(by, m ? wire_.answer(from_->reply()) : Expected<Val>(Unexpected(std::move(m.error()))), bool(m), who, *server_, method_, unsure_));
        return std::optional<Val>();
    }
    Val result() override { return std::move(result_); }
    bool unsure() const override { return unsure_; }

private:
    const std::shared_ptr<const ForeignServer> server_;      // it has the description
    const service::Method& method_;
    const Wire wire_;
    WireShapes shapes_;
    const std::shared_ptr<ServiceStream> from_;
    size_t n_{};
    Val result_;
    bool unsure_{};
};

// A method that this language has no words for.
Expected<void> can_call(const std::string& who, const service::Method& m)
{
    if (m.outputs.size() < 2) return {};
    return fail("0A000", std::format("`{}` sends {} streams at once, and a program reads one", who, m.outputs.size()), "an interface whose method sends one, of an enum, says the same");
}

}

Expected<Val> call_service(Run& by, const std::string& name, const std::string& fn, std::vector<Val> args)
{
    auto& session = by.session();
    const std::string who = name + "." + fn;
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
        struct Request {
            Image command;
            std::vector<ServiceMessages> inputs;
        };
        auto request = [&]() -> Expected<Request> {
            LOGOS_TRY(method, method_of(*server, interface, fn));
            LOGOS_TRY_VOID(can_call(who, *method));
            const Wire wire(*server->described->read, name, *method);
            Request r;
            LOGOS_TRY(r.command, wire.command(argument));
            LOGOS_TRY(r.inputs, wire.inputs(argument, [&] { return by.ctx().poll_interrupt(); }));
            return r;
        }();
        if (!request) {
            // Nothing goes to the service, so it cannot say that it has the method by now, or the field.
            const auto state = sqlstate(request.error());
            if (!std::exchange(kept, false) || state == "54000" || state == "57014") return Unexpected(std::move(request.error()));
            const auto before = server->described->digest;
            auto again = ask();
            if (!again && sqlstate(again.error()) == "57014") return Unexpected(std::move(again.error()));
            if (!again || server->described->digest == before) return Unexpected(std::move(request.error()));
            continue;
        }
        kept = false;
        const Wire wire(*server->described->read, name, *method);
        const auto& digest = server->described->digest;
        const bool streams = !method->inputs.empty() || !method->outputs.empty();
        LOGOS_TRY(const auto peer, session.service_peer(*server));
        LOGOS_TRY_VOID(by.end_transaction());      // nothing of the database is held while it waits
        std::shared_ptr<ServiceStream> stream;
        auto answer = [&]() -> Expected<std::optional<Image>> {
            const Outside outside(session, name);
            const auto caller = caller_of(by);
            if (!streams) return peer->call(interface.name, digest, request->command, caller);
            LOGOS_TRY(stream, peer->open(interface.name, digest, request->command, std::move(request->inputs), method->outputs.size(), caller));
            if (!stream) return std::optional<Image>();
            if (!method->outputs.empty()) return std::optional(Image());
            LOGOS_TRY(const auto more, stream->next(caller));
            if (more) return service_no_answer(std::format("{}: a message, and the method sends none", who));
            return std::optional(stream->reply());
        }();
        if (answer && !*answer) {
            if (asked == 2) return service_unavailable(std::format("{}: the service says something else of itself each time that it is asked ({})", who, address_of(*server)));
            LOGOS_TRY_VOID(ask());
            continue;
        }
        if (answer && !method->outputs.empty()) return by.stream(who, std::make_unique<Coming>(server, *method, std::move(stream)));
        bool unsure = false;
        const bool answered = bool(answer);
        auto value = settled(by, answered ? wire.answer(**answer) : Expected<Val>(Unexpected(std::move(answer.error()))), answered, who, *server, *method, unsure);
        if (by.action) {
            if (value) by.action->answered = true;
            else if (unsure) by.action->unsure = true;
        }
        return value;
    }
}

namespace {

// What a stub gave, or failed with, as the service would.
Stubbed as_the_service(const Wire& wire, const service::Description& d, const std::string& who, const service::Method& m, Expected<Val> v)
{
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
        return {fail("42704", std::format("`{}` has no error `{}`: its interface says that it gives no `Err`", who, kind), "`fail(\"service_error\", ..)` is what a call gives when the service itself fails"), true};
    }
    auto data = error_data(v.error());
    if (!data) return {Unexpected(std::move(data.error()))};
    const auto& err = m.result.args[1];
    const bool sum = err.kind == service::Type::sum;
    if (sum ? kind == "service_error" : kind == "service_error" && data->null()) return {std::move(v)};
    if (!sum && kind != "service_error") {
        return {fail("42704", std::format("`{}` has no error `{}`", who, kind), std::format("its `Err` is {}, and comes as `service_error`: `fail(\"service_error\", \"..\", ..)`", d.shown(err))), true};
    }
    auto reply = wire.refusal(kind, *data);
    if (!reply) return {Unexpected(std::move(reply.error())), true};
    return {wire.answer(*reply)};
}

// A stub's stream, as the service's.
class Instead final: public StreamSource {
public:
    // `server`: null, if nothing is known of the interface.
    Instead(std::shared_ptr<const ForeignServer> server, const service::Method* m, std::string who, std::unique_ptr<StreamSource> from):
        server_(std::move(server)), method_(m), who_(std::move(who)), from_(std::move(from)) {}

    Expected<std::optional<Val>> next(Run& by) override
    {
        auto x = from_->next(by);
        if (!method_) {
            if (!x) say(x.error(), false);
            else if (!*x) result_ = from_->result();
            return x;
        }
        const auto& d = *server_->described->read;
        const Wire wire(d, server_->name, *method_);
        if (x && *x) {
            auto image = wire.message(**x, n_);
            if (!image) {
                say(image.error(), true);
                return Unexpected(std::move(image.error()));
            }
            LOGOS_TRY(auto v, wire.message(*image, n_++, shapes_));
            return std::optional(std::move(v));
        }
        auto r = as_the_service(wire, d, who_, *method_, x ? Expected<Val>(from_->result()) : Expected<Val>(Unexpected(std::move(x.error()))));
        if (!r.value) {
            say(r.value.error(), r.wrong);
            return Unexpected(std::move(r.value.error()));
        }
        result_ = std::move(*r.value);
        return std::optional<Val>();
    }
    Val result() override { return std::move(result_); }
    bool unsure() const override { return unsure_; }
    bool wrong() const override { return wrong_; }

private:
    const std::shared_ptr<const ForeignServer> server_;
    const service::Method* const method_;
    const std::string who_;
    const std::unique_ptr<StreamSource> from_;
    WireShapes shapes_;
    size_t n_{};
    Val result_;
    bool unsure_{}, wrong_{};

    void say(const Error& e, bool wrong)
    {
        const auto kind = error_kind(e);
        unsure_ = kind == "no_answer" || kind == "bad_answer";
        wrong_ = wrong;
    }
};

}

Stubbed call_stub(Run& by, const std::string& name, const std::string& fn, const Val& with, std::vector<Val> args)
{
    const std::string who = name + "." + fn;
    auto server = by.ctx().st->catalog().server(name);
    auto run = [&](std::vector<Val> given) -> Expected<Val> {
        // A method without parameters is stubbed as it is called, `fn close() { .. }`.
        const auto& stub = with.as<FnO>();
        if (given.size() == 1 && stub.program->codes[size_t(stub.code)].params == 0 && (given[0].null() || (given[0].is(VT::doc) && given[0].as<DocO>().v.empty()))) given.clear();
        LOGOS_TRY(auto v, by.apply(with, std::move(given)));
        if (v.is(VT::relation)) return by.rows(v);
        return v;
    };
    const auto instead = [&](Val& v, const service::Method* m) -> Stubbed {
        auto& s = v.as<StreamO>();
        if (s.at != StreamO::At::fresh) return {fail("55000", std::format("the stub of `{}` gives a stream that has been read", who)), true};
        auto from = std::move(s.from);
        s.leave();
        return {by.stream(who, std::make_unique<Instead>(m ? server : nullptr, m, who, std::move(from)))};
    };
    if (!server || !server->interface()) {
        auto v = run(std::move(args));
        if (v && v->is(VT::stream)) return instead(*v, nullptr);
        return {std::move(v)};
    }
    auto method = method_of(*server, *server->interface(), fn);
    if (!method) return {Unexpected(std::move(method.error())), true};
    if (auto can = can_call(who, **method); !can) return {Unexpected(std::move(can.error())), true};
    const auto& d = *server->described->read;
    const Wire wire(d, name, **method);
    // As the service would get it; a call with a document that does not fit fails as a service's.
    auto given = [&]() -> Expected<Val> {
        LOGOS_TRY(const auto argument, argument_of(name, fn, std::move(args)));
        LOGOS_TRY(const auto command, wire.command(argument));
        LOGOS_TRY(const auto inputs, wire.inputs(argument, [&] { return by.ctx().poll_interrupt(); }));
        return wire.argument(command, inputs);
    }();
    if (!given) return {Unexpected(std::move(given.error()))};
    auto v = run({std::move(*given)});
    if (v && !(*method)->outputs.empty()) {
        if (!v->is(VT::stream)) return {fail("42804", std::format("`{}` gives a stream, and its stub gives {}", who, kind_of(*v)), "`return stream(@[..], result);` in the stub"), true};
        return instead(*v, *method);
    }
    return as_the_service(wire, d, who, **method, std::move(v));
}

}
