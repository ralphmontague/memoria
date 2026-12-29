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

#include "served.hpp"
#include "streams.hpp"

#include "../catalog/catalog.hpp"

#include <memoria/sql/binary_codec.hpp>
#include <memoria/sql/errors.hpp>
#include <memoria/sql/service_peer.hpp>

#include <algorithm>
#include <array>
#include <cstring>
#include <format>
#include <functional>
#include <variant>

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

// Whether an error that is not the service's answer says that the call has done nothing.
bool nothing_done(const Error& e)
{
    const auto kind = error_kind(e);
    return kind == "unavailable" || kind == "service_error";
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

std::string Callee::shown() const { return object.null() ? service : shown_object(service, object.as<ObjectO>().interface); }

Unexpected gone_object(const ObjectO& o) { return fail("55000", std::format("this object, a `{}`, was given back when its run ended", shown_object(o.service, o.interface))); }

Expected<const service::Method*> method_of(std::string_view of, const service::Interface& i, std::string_view name)
{
    if (const auto* m = i.method(name)) return m;
    std::vector<std::string> all;
    for (const auto& m: i.methods) all.push_back(m.name);
    const auto near = nearest(name, all);
    std::string list;
    for (const auto& n: all) list += (list.empty() ? "" : ", ") + n;
    return fail("42883", std::format("{} has no method `{}`", of, name), near.empty() ? std::format("`{}` has {}", i.name, list) : std::format("is `{}` meant?", near));
}

Expected<Val> argument_of(const std::string& who, std::vector<Val> args)
{
    if (args.size() > 1) return fail("42883", std::format("`{}` takes one document, {} arguments given", who, args.size()), std::format("`{}(@{{name: value}})`", who));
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

// The objects of one service in the documents of a call.
class OfService final: public WireObjects {
public:
    OfService(Run& by, std::string service): by_(by), service_(std::move(service)) {}
    std::shared_ptr<ServiceHold> session;      // where the command has to go, by the objects in it; then where the answer is from
    std::vector<Val> used;                     // those in the command: not to be given back before the service has it, and over QUIC that may overtake it

    Expected<Val> taken(const Ref& ref, const std::string& interface, const std::string&) override
    {
        // An actor of another msqld is there after its session, and is not given back.
        return by_.object(service_, interface, ref, actor_in(ref) ? nullptr : session);
    }
    Expected<std::optional<Ref>> given(const Val& v, const std::string& interface, const std::string& where) override
    {
        if (!v.is(VT::object)) return std::optional<Ref>();
        const auto& o = v.as<ObjectO>();
        if (o.gone) return gone_object(o);
        const std::string is = shown_object(o.service, o.interface);
        if (o.service != service_) return fail("0A000", std::format("{}an object of the service `{}`, and `{}` does not know it", where, o.service, service_));
        if (o.interface != interface && !(interface == AnyActor && actor_in(o.id))) return fail("42804", std::format("{}a `{}`, a `{}` expected", where, is, shown_object(service_, interface)));
        LOGOS_TRY_VOID(goes_by(o));
        used.push_back(v);
        return std::optional(o.id);
    }
    Expected<void> goes_by(const ObjectO& o)
    {
        if (!o.by || o.by == session) return {};
        if (session) return service_unavailable(std::format("the objects of the service `{}` in this call are of two connections, and it knows those of one", service_));
        session = o.by;
        return {};
    }

private:
    Run& by_;
    const std::string service_;
};

ServiceCaller caller_of(Run& by) { return {by.ctx().interrupt, by.ctx().deadline, by.action ? by.action->key : std::string()}; }

// What came of a call, for the program. `refused`: the service's answer says that it has done nothing. `unsure`: nobody knows what it has.
Expected<Val> settled(Run& by, Expected<Val> v, bool answered, bool refused, const std::string& who, const ForeignServer& s, bool& unsure)
{
    unsure = !v && !(answered ? refused : nothing_done(v.error()));
    if (!answered) { LOGOS_TRY_VOID(by.ctx().poll_interrupt()); }     // it was this that ended the wait
    if (!v && !has_sqlstate(v.error())) return raised("no_answer", std::format("{}: {} ({})", who, v.error().message(), address_of(s)), {});
    return v;
}

// The messages of a service, while its call goes on.
class Coming final: public StreamSource {
public:
    // Makes the call again, by what the service says of itself now.
    using Again = std::function<Expected<std::unique_ptr<StreamSource>>(Run&)>;
    Coming(Run& by, std::shared_ptr<const ForeignServer> server, const std::string& of, const service::Method& m, std::shared_ptr<ServiceStream> from, std::vector<Val> used, Again again):
        used_(std::move(used)), server_(std::move(server)), method_(m), who_(of + "." + m.name), objects_(by, server_->name), wire_(*server_->described->read, of, m, mark_here(by.session()), &objects_),
        from_(std::move(from)), again_(std::move(again)) {}

    Expected<std::optional<Val>> next(Run& by) override
    {
        if (instead_) return others(by);
        auto m = [&] {
            const Outside outside(by.session(), server_->name, !from_->ready());
            return from_->next(caller_of(by));
        }();
        const std::string& who = who_;
        if (m && !*m && from_->changed()) {
            if (!again_) {
                m = service_unavailable(std::format("{}: the service {} ({})", who,
                                                    method_.inputs.empty() ? "says something else of itself each time that it is asked" : "has become another one, and what goes to it has been read already", address_of(*server_)));
            }
            else {
                LOGOS_TRY(instead_, std::exchange(again_, {})(by));
                return others(by);
            }
        }
        if (m) objects_.session = from_->by();
        if (m && *m) {
            bytes += std::max<size_t>((*m)->size(), 64);
            auto v = settled(by, wire_.message(**m, n_++, shapes_, memory), true, false, who, *server_, unsure_);
            if (!v && objects_.session) objects_.session->lost();
            if (!v) return Unexpected(std::move(v.error()));
            return std::optional(std::move(*v));
        }
        bool refused = false;
        auto r = m ? wire_.answer(from_->reply(), &refused) : Expected<Val>(Unexpected(std::move(m.error())));
        if (m && !r && !refused && objects_.session) objects_.session->lost();
        LOGOS_TRY(result_, settled(by, std::move(r), bool(m), refused, who, *server_, unsure_));
        return std::optional<Val>();
    }
    Val result() override { return instead_ ? instead_->result() : std::move(result_); }
    bool unsure() const override { return instead_ ? instead_->unsure() : unsure_; }

private:
    Expected<std::optional<Val>> others(Run& by)
    {
        auto r = instead_->next(by);
        bytes = instead_->bytes;
        memory = instead_->memory;
        return r;
    }

    const std::vector<Val> used_;                            // the objects of its call, till it ends
    const std::shared_ptr<const ForeignServer> server_;      // it has the description
    const service::Method& method_;
    const std::string who_;
    OfService objects_;
    const Wire wire_;
    WireShapes shapes_;
    const std::shared_ptr<ServiceStream> from_;
    Again again_;
    std::unique_ptr<StreamSource> instead_;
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

constexpr int MostAsked = 4;

// Its stream, or its answer. `asked`: how often the service has become another one meanwhile.
Expected<std::variant<Val, std::unique_ptr<StreamSource>>> called(Run& by, const Callee& of, const std::string& fn, const Val& argument, int asked)
{
    using Called = std::variant<Val, std::unique_ptr<StreamSource>>;
    auto& session = by.session();
    const std::string& name = of.service;
    const std::string shown = of.shown(), who = shown + "." + fn;
    const ObjectO* object = of.object.null() ? nullptr : &of.object.as<ObjectO>();
    if (object && object->gone) return gone_object(*object);
    LOGOS_TRY(auto server, session.service(name));
    const auto ask = [&]() -> Expected<void> {
        LOGOS_TRY_VOID(by.end_transaction());
        LOGOS_TRY(auto d, ask_description(session, by.ctx(), *server));
        auto x = std::make_shared<ForeignServer>(*server);
        x->described = d;
        LOGOS_TRY_VOID(by.keep_description(*server, std::move(d)));
        server = std::move(x);
        return {};
    };
    bool kept = !asked && server->interface();    // what it said of itself was asked for earlier
    if (!kept) { LOGOS_TRY_VOID(ask()); }
    // Once more when the service has become another one, and a few times for that it does so while it is asked.
    for (;; asked++) {
        const auto& root = *server->interface();
        const auto& read = *server->described->read;
        const service::Method* method = nullptr;
        OfService objects(by, name);
        struct Request {
            Image command;
            std::vector<ServiceMessages> inputs;
        };
        auto request = [&]() -> Expected<Request> {
            const auto* interface = object ? read.interface(object->interface) : &root;
            if (!interface) return fail("42883", std::format("`{}` says nothing of the methods of `{}`", name, object->interface));
            LOGOS_TRY(method, method_of(object ? std::format("a `{}`", shown) : std::format("the service `{}`", name), *interface, fn));
            LOGOS_TRY_VOID(can_call(who, *method));
            if (object) { LOGOS_TRY_VOID(objects.goes_by(*object)); }
            const Wire wire(read, shown, *method, mark_here(session), &objects);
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
        const Wire wire(read, shown, *method, mark_here(session), &objects);
        const auto& digest = server->described->digest;
        const bool streams = !method->inputs.empty() || !method->outputs.empty();
        LOGOS_TRY(const auto peer, session.service_peer(*server));
        LOGOS_TRY_VOID(by.end_transaction());      // nothing of the database is held while it waits
        std::shared_ptr<ServiceStream> stream;
        const ServiceTo to{root.name, object ? std::optional(object->id) : std::nullopt, objects.session, method->gives};
        auto answer = [&]() -> Expected<std::optional<Image>> {
            const Outside outside(session, name);
            const auto caller = caller_of(by);
            if (!streams) {
                LOGOS_TRY(auto r, peer->call(to, digest, request->command, caller));
                if (!r) return std::optional<Image>();
                objects.session = std::move(r->by);
                return std::optional(std::move(r->document));
            }
            LOGOS_TRY(stream, peer->open(to, digest, request->command, std::move(request->inputs), method->outputs.size(), caller));
            if (!stream) return std::optional<Image>();
            if (!method->outputs.empty()) return std::optional(Image());
            LOGOS_TRY(const auto more, stream->next(caller));
            if (more) return service_no_answer(std::format("{}: a message, and the method sends none", who));
            objects.session = stream->by();
            return std::optional(stream->reply());
        }();
        if (answer && !*answer) {
            if (asked == MostAsked) return service_unavailable(std::format("{}: the service says something else of itself each time that it is asked ({})", who, address_of(*server)));
            LOGOS_TRY_VOID(ask());
            continue;
        }
        if (answer && !method->outputs.empty()) {
            Coming::Again again;
            if (method->inputs.empty() && asked < MostAsked) {
                again = [of, fn, argument, asked](Run& now) -> Expected<std::unique_ptr<StreamSource>> {
                    LOGOS_TRY(auto x, called(now, of, fn, argument, asked + 1));
                    if (auto* s = std::get_if<1>(&x)) return std::move(*s);
                    return made_stream(Val::of(VT::array, new ArrayO), std::move(std::get<0>(x)));      // it sends none by now
                };
            }
            if (object) objects.used.push_back(of.object);
            return Called(std::make_unique<Coming>(by, server, shown, *method, std::move(stream), std::move(objects.used), std::move(again)));
        }
        bool unsure = false, refused = false;
        const bool answered = bool(answer);
        auto v = answered ? wire.answer(**answer, &refused) : Expected<Val>(Unexpected(std::move(answer.error())));
        if (answered && !v && !refused && objects.session) objects.session->lost();      // what it gave, nobody has
        auto value = settled(by, std::move(v), answered, refused, who, *server, unsure);
        if (by.action) {
            if (value) by.action->answered = true;
            else if (unsure) by.action->unsure = true;
        }
        if (!value) return Unexpected(std::move(value.error()));
        return Called(std::move(*value));
    }
}

}

Expected<Val> call_service(Run& by, const Callee& of, const std::string& fn, std::vector<Val> args)
{
    const std::string who = of.shown() + "." + fn;
    LOGOS_TRY_VOID(by.session().service(of.service));
    LOGOS_TRY(const auto argument, argument_of(who, std::move(args)));
    LOGOS_TRY(auto x, called(by, of, fn, argument, 0));
    if (auto* s = std::get_if<1>(&x)) return by.stream(who, std::move(*s));
    return std::move(std::get<0>(x));
}

namespace {

// The objects that a test's stubs give, and get back.
class OfStub final: public WireObjects {
public:
    OfStub(Run& by, const service::Description& d, std::string service): by_(by), d_(d), service_(std::move(service)) {}

    Expected<Val> taken(const Ref& ref, const std::string& interface, const std::string&) override
    {
        uint64_t n = 0;
        std::memcpy(&n, ref.data(), sizeof(n));
        const Val& v = all_.at(n);
        if (v.is(VT::object)) return v;
        return by_.object(service_, interface, ref, nullptr, v);
    }
    Expected<std::optional<Ref>> given(const Val& v, const std::string& interface, const std::string& where) override
    {
        const std::string wanted = shown_object(service_, interface);
        if (v.is(VT::object)) {
            const auto& o = v.as<ObjectO>();
            if (o.gone) return gone_object(o);
            if (o.service != service_) return fail("0A000", std::format("{}an object of the service `{}`, and `{}` does not know it", where, o.service, service_));
            if (o.interface != interface) return fail("42804", std::format("{}a `{}`, a `{}` expected", where, shown_object(service_, o.interface), wanted));
        }
        else if (v.is(VT::doc)) {
            const auto& d = v.as<DocO>();
            const auto* i = d_.interface(interface);
            for (size_t k = 0; k < d.v.size(); k++) {
                const auto& name = d.shape->names[k];
                if (!d.v[k].is(VT::fn)) return fail("42804", std::format("{}{}: {}, and an object of a stub is a document of functions", where, name, kind_of(d.v[k])));
                if (i) { LOGOS_TRY_VOID(method_of(std::format("{}a `{}`", where, wanted), *i, name)); }
            }
        }
        else return std::optional<Ref>();
        Ref ref{};
        const uint64_t n = all_.size();
        std::memcpy(ref.data(), &n, sizeof(n));
        all_.push_back(v);
        return std::optional(ref);
    }

private:
    Run& by_;
    const service::Description& d_;
    const std::string service_;
    std::vector<Val> all_;
};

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
    Instead(std::shared_ptr<const ForeignServer> server, const service::Method* m, std::string of, std::string who, std::unique_ptr<StreamSource> from):
        server_(std::move(server)), method_(m), of_(std::move(of)), who_(std::move(who)), from_(std::move(from)) {}

    Expected<std::optional<Val>> next(Run& by) override
    {
        auto x = from_->next(by);
        if (!method_) {
            if (!x) say(x.error(), false);
            else if (!*x) result_ = from_->result();
            return x;
        }
        const auto& d = *server_->described->read;
        OfStub objects(by, d, server_->name);
        const Wire wire(d, of_, *method_, mark_here(by.session(), true), &objects);
        if (x && *x) {
            auto image = wire.message(**x, n_);
            if (!image) {
                say(image.error(), true);
                return Unexpected(std::move(image.error()));
            }
            LOGOS_TRY(auto v, wire.message(*image, n_++, shapes_, memory));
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
    const std::string of_, who_;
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

Stubbed call_stub(Run& by, const Callee& of, const std::string& fn, const Val& with, std::vector<Val> args)
{
    const std::string& name = of.service;
    const std::string shown = of.shown(), who = shown + "." + fn;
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
        return {by.stream(who, std::make_unique<Instead>(m ? server : nullptr, m, shown, who, std::move(from)))};
    };
    const auto* interface = !server ? nullptr : of.object.null() ? server->interface() : server->interface() ? server->described->read->interface(of.object.as<ObjectO>().interface) : nullptr;
    if (!interface) {
        auto v = run(std::move(args));
        if (v && v->is(VT::stream)) return instead(*v, nullptr);
        return {std::move(v)};
    }
    auto method = method_of(of.object.null() ? std::format("the service `{}`", name) : std::format("a `{}`", shown), *interface, fn);
    if (!method) return {Unexpected(std::move(method.error())), true};
    if (auto can = can_call(who, **method); !can) return {Unexpected(std::move(can.error())), true};
    const auto& d = *server->described->read;
    OfStub objects(by, d, name);
    const Wire wire(d, shown, **method, mark_here(by.session(), true), &objects);
    // As the service would get it; a call with a document that does not fit fails as a service's.
    auto given = [&]() -> Expected<Val> {
        LOGOS_TRY(const auto argument, argument_of(who, std::move(args)));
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
