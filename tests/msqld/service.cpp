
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
// The service of services_test.py: acme.logos's interfaces over HRPC, on several transports at once, and a
// bad one when it is told so. What it is told stands in the account that Bank's methods are given:
//
//   balance "!sleep:MS"     answers after so long, or at once when it is cancelled or somebody asks for "!wake"
//   balance "!never"        does not answer, a cancel neither
//   balance "!cut"          cuts the connection
//   balance "!fail:TEXT"    the handler fails
//   balance "!garbage"      so too, with what is no text, and 100 KB of it
//   balance "!text"         a text for the number that the description says
//   balance "!nothing"      no result at all
//   balance "!fat:MIB"      a text of so many MiB for it
//   balance "!drain"        the service closes the connection in good order; this call is answered
//   balance "!who"          Err: "ACTION LEFT_MS", what the caller tells of itself
//   balance "!count:NAME"   how often `pay` was called for NAME, "!calls", "!cancels", "!sessions" of everything,
//                           "!sleeping" of those that sleep now
//   pay                     is counted under its account, and with "!SOMETHING/NAME" does SOMETHING after it;
//                           after "!sleep:MS/NAME" it is answered as any other
//
// Of Talk, `how` has more words:
//
//   tell "!fail:N"          the handler fails after N messages; "!cut:N", "!stall:N" (till it is cancelled),
//                           "!bad:N" (a text for a part), "!nothing:N" (then no result), "!endless:0"
//   tell "!slow:MS"         so long before each message; "!fat:KIB": a text so long in each
//   add "!NAME"             the items, whose qty are 0, 1, .., are counted for NAME: "!taken:NAME" of balance,
//                           "!whole:NAME" 1 when their end came
//   add "!slow:MS/NAME"     so long before each item; "!early:N/NAME" answers after N items
//   balance "!told"         messages of `tell` that went out; "!parted" its calls that ended before their end
//
// Of Store, `at` says more: "snapshot" at 1000000 + MS answers after so long whether it is cancelled or not, and at 2000000
// it cuts the connection. A session's objects end with it. Of all sessions together, by balance:
//
//   "!given", "!back"       Refs given, and given back; "!ended" those that a session's end took
//   "!strange"              commands to objects that were not there, and Refs given back once too often
//
//   msqld_test_service --port PORT [--h2c PORT] [--h2 PORT] [--h3 PORT] [--quic PORT] [--pki DIR]
//       [--clients] [--mute] [--describe no|other|never|undigested|lies|cut] [--calls N]
//
// --clients: h2, h3 and quic want a certificate of the PKI's. --mute: who gives an object back hears nothing. It says "ready" and serves till SIGTERM.

#include "../unit/data/services/acme_service.hpp"

#include <memoria/hrpc/interface.hpp>
#include <memoria/memoria_core.hpp>
#include <memoria/reactor/application.hpp>
#include <memoria/reactor/hrpc/http.hpp>
#include <memoria/reactor/reactor.hpp>
#ifdef MSQLD_HRPC_QUIC
#include <memoria/reactor/hrpc/quic.hpp>
#endif

#include "../http/http_test_support.hpp"
#include "idl/describe_client.hpp"

#include <atomic>
#include <charconv>
#include <chrono>
#include <csignal>
#include <fstream>
#include <iterator>
#include <map>
#include <tuple>

using namespace memoria;
namespace st = memoria::hrpc::st;
namespace rh = memoria::reactor::hrpc;
using acme::service::Bytes;
using ContextP = PoolSharedPtr<st::Context>;

namespace {

struct Options {
    int port{}, h2c{}, h2{}, h3{}, quic{};
    std::string pki, describe;
    bool clients{}, mute{};
    int calls{100};
} options;

std::map<std::string, int64_t, std::less<>> paid;
int64_t calls = 0, cancels = 0, sessions = 0, sleeping = 0, wakes = 0, told = 0, parted = 0;
std::map<std::string, int64_t, std::less<>> taken, whole;
std::atomic<bool> stopping{false};
std::map<const st::Session*, std::shared_ptr<acme::service::Objects>> objects;
int64_t given = 0, back = 0, ended = 0, strange = 0;         // of sessions that have ended

int64_t number(std::string_view s)
{
    int64_t n = 0;
    (void)std::from_chars(s.data(), s.data() + s.size(), n);
    return n;
}

// What a name with a "!" says; none: it is a name.
std::optional<Expected<Bytes>> special(std::string_view what, const ContextP& ctx)
{
    using R = std::expected<int64_t, std::string_view>;
    if (!what.starts_with('!')) return std::nullopt;
    what.remove_prefix(1);
    what = what.substr(0, what.find('/'));
    const auto name = what.substr(0, what.find(':'));
    const auto with = name.size() < what.size() ? what.substr(name.size() + 1) : std::string_view();
    auto doc = acme::service::document();
    const auto count = [&](int64_t n) -> Expected<Bytes> { return acme::service::reply<R>(doc, R(n)); };
    if (name == "sleep") {
        const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(number(with));
        struct Asleep {
            Asleep() { sleeping++; }
            ~Asleep() { sleeping--; }
        } asleep;
        const auto woken = wakes;
        while (std::chrono::steady_clock::now() < until && !stopping && woken == wakes) {
            if (ctx->is_cancelled()) {
                cancels++;
                return make_error(ErrorCode::CONFLICT, "cancelled");
            }
            fibers::this_fiber::sleep_for(std::chrono::milliseconds(2));
        }
        return count(number(with));
    }
    if (name == "never") {
        while (!stopping) fibers::this_fiber::sleep_for(std::chrono::milliseconds(20));
        return count(0);
    }
    if (name == "cut") {
        ctx->session()->terminate("told so");
        return count(0);
    }
    if (name == "fail") return make_error(ErrorCode::CONFLICT, "{}", with);
    if (name == "wake") return count(++wakes);
    if (name == "garbage") {
        using namespace std::string_literals;
        auto text = "bad \xFF\xC3( and \0 zero \xE2\x82\xAC "s;
        while (text.size() < 100'000) text += "\xC3\xA9\xFE";
        return make_error(ErrorCode::CONFLICT, "{}", text);
    }
    if (name == "text") return acme::service::reply(doc, std::string_view("a text"));
    if (name == "nothing") return acme::service::image(doc, {});
    if (name == "fat") return acme::service::reply(doc, std::string_view(std::string(size_t(number(with)) << 20, 'x')));
    if (name == "drain") {
        (void)ctx->session()->drain();
        return count(1);
    }
    if (name == "who") {
        const auto from = hrpc::CallerInfo::of(ctx->request());
        const auto said = from.action + " " + std::to_string(from.left ? from.left->count() : -1);
        return acme::service::reply<R>(doc, std::unexpected(std::string_view(said)));
    }
    if (name == "count") {
        const auto it = paid.find(with);
        return count(it == paid.end() ? 0 : it->second);
    }
    if (name == "calls") return count(calls);
    if (name == "cancels") return count(cancels);
    if (name == "sessions") return count(sessions);
    if (name == "sleeping") return count(sleeping);
    if (name == "told") return count(told);
    if (name == "parted") return count(parted);
    if (name == "ended") return count(ended);
    for (const auto& [word, was, of]: {std::tuple("given", given, &acme::service::Objects::given), std::tuple("back", back, &acme::service::Objects::back),
                                       std::tuple("strange", strange, &acme::service::Objects::strange)}) {
        if (name != word) continue;
        int64_t n = was;
        for (const auto& [s, o]: objects) n += (*o).*of;
        return count(n);
    }
    for (const auto& [word, of]: {std::pair("taken", &taken), std::pair("whole", &whole)}) {
        if (name != word) continue;
        const auto it = of->find(with);
        return count(it == of->end() ? 0 : it->second);
    }
    return make_error(ErrorCode::INVALID_ARGUMENT, "\"!{}\" is not known", what);
}

void nap(int64_t ms) { if (ms) fibers::this_fiber::sleep_for(std::chrono::milliseconds(ms)); }

Expected<Bytes> talk(std::span<const uint8_t> command, const ContextP& ctx)
{
    calls++;
    const auto cmd = acme::service::must(logos::idl::document_of(command));
    const auto t = acme::Talk__tell::view(cmd.root_object());
    const auto a = acme::Talk__add::view(cmd.root_object());
    std::string how(t ? t->how() : a ? a->how() : std::string_view());
    std::string_view what = how;
    std::string name;
    int64_t n = 0;
    if (what.starts_with('!')) {
        what.remove_prefix(1);
        if (const auto i = what.find('/'); i != what.npos) {
            name = what.substr(i + 1);
            what = what.substr(0, i);
        }
        if (const auto i = what.find(':'); i != what.npos) {
            n = number(what.substr(i + 1));
            what = what.substr(0, i);
        }
        else if (a) name = what;
    }
    else what = {};
    std::optional<Error> left;
    const auto put = [&](const Bytes& m) {
        if (auto r = hrpc::put_out(*ctx, 0, m); !r) {
            left = std::move(r.error());
            parted++;
            return false;
        }
        return true;
    };
    const auto gone = [&]() -> Expected<Bytes> { return left ? Expected<Bytes>(std::unexpected(std::move(*left))) : make_error(ErrorCode::CLOSED, "the caller has left"); };
    if (t && !what.empty()) {
        const std::string text = what == "fat" ? std::string(size_t(n) << 10, 'x') : "x";
        for (int64_t i = 0; i < t->n() || what == "endless"; i++) {
            if (what != "slow" && what != "fat" && what != "endless" && i == n) {
                if (what == "fail") return make_error(ErrorCode::CONFLICT, "told so");
                if (what == "cut") {
                    ctx->session()->terminate("told so");
                    return gone();
                }
                if (what == "nothing") {
                    auto doc = acme::service::document();
                    return acme::service::image(doc, {});
                }
                if (what == "stall") {
                    sleeping++;
                    while (!stopping && !ctx->is_cancelled()) nap(2);
                    sleeping--;
                    cancels++;
                    return gone();
                }
                if (what == "bad") {
                    auto doc = acme::service::document();
                    if (!put(acme::service::reply(doc, std::string_view("a text")))) return gone();
                    continue;
                }
            }
            if (what == "slow") nap(n);
            if (!put(acme::service::part(i, text))) return gone();
            told++;
        }
        return acme::service::used(t->n());
    }
    if (a && !what.empty()) {
        for (int64_t i = 0;; i++) {
            if (what == "slow") nap(n);
            if (what == "early" && i == n) break;
            auto m = hrpc::take_in(*ctx, 0);
            if (!m) {
                cancels++;
                return std::unexpected(std::move(m.error()));
            }
            if (!*m) {
                whole[name]++;
                break;
            }
            const auto one = acme::service::must(logos::idl::document_of(std::span<const uint8_t>(**m)));
            const auto item = acme::Item::view(one.root_object());
            if (!item || item->qty() != i) return make_error(ErrorCode::CONFLICT, "not in their order");
            taken[name]++;
        }
        auto doc = acme::service::document();
        using R = std::expected<int64_t, std::string_view>;
        return acme::service::reply<R>(doc, R(taken[name]));
    }
    auto r = acme::service::talk(command, [&](const Bytes& m) {
        const bool out = put(m);
        told += out;
        return out;
    }, [&](size_t k) { return hrpc::take_in(*ctx, k); });
    return r ? Expected<Bytes>(std::move(*r)) : gone();
}

Expected<Bytes> answer(std::span<const uint8_t> command, const ContextP& ctx)
{
    calls++;
    const auto cmd = acme::service::must(logos::idl::document_of(command));
    if (const auto c = acme::Bank__pay::view(cmd.root_object())) {
        const std::string account(c->account());
        paid[account.substr(account.find('/') + 1)]++;
        if (auto r = special(account, ctx); r && !(*r && account.starts_with("!sleep"))) return std::move(*r);
    }
    if (const auto c = acme::Bank__balance::view(cmd.root_object())) {
        const std::string account(c->account());
        if (auto r = special(account, ctx)) return std::move(*r);
    }
    auto r = acme::service::answer(command);
    if (!r) return make_error(ErrorCode::UNSUPPORTED, "no such command");
    return std::move(*r);
}

acme::service::Objects& objects_of(const ContextP& ctx)
{
    static uint64_t sessions_with = 0;
    auto& o = objects[ctx->session().get()];
    if (!o) o = std::make_shared<acme::service::Objects>(++sessions_with);
    return *o;
}

Expected<Bytes> store(std::span<const uint8_t> command, const ContextP& ctx)
{
    calls++;
    const auto cmd = acme::service::must(logos::idl::document_of(command));
    if (const auto c = acme::Store__snapshot::view(cmd.root_object()); c && c->at() >= 1'000'000) {
        if (c->at() >= 2'000'000) ctx->session()->terminate("told so");
        sleeping++;
        nap(c->at() - 1'000'000);
        sleeping--;
    }
    auto r = objects_of(ctx).call(std::nullopt, command, [&](const Bytes& m) { return bool(hrpc::put_out(*ctx, 0, m)); });
    return r ? Expected<Bytes>(std::move(*r)) : make_error(ErrorCode::UNSUPPORTED, "no such command");
}

// What is for an object.
Expected<hrpc::Response> object(ContextP ctx)
{
    LOGOS_TRY(const auto command, hrpc::interface_command(ctx->request()));
    logos::idl::ObjectId id;
    const auto to = ctx->endpoint_id();
    static_assert(sizeof(id) == sizeof(to));
    std::memcpy(&id, &to, sizeof(id));
    auto& all = objects_of(ctx);
    auto doc = acme::service::document();
    if (const auto n = hrpc::released(command)) {
        if (!all.release(id, *n)) return hrpc::interface_refusal(hrpc::HrpcErrors::INVALID_ENDPOINT, "no such object");
        while (options.mute && !stopping && !ctx->session()->is_closed()) fibers::this_fiber::sleep_for(std::chrono::milliseconds(20));
        return hrpc::interface_response(acme::service::image(doc, {}));
    }
    calls++;
    const auto r = all.call(id, command, [&](const Bytes& m) { return bool(hrpc::put_out(*ctx, 0, m)); });
    if (!r) return hrpc::interface_refusal(hrpc::HrpcErrors::INVALID_ENDPOINT, "no such object");
    return hrpc::interface_response(*r);
}

// `Describe` as --describe says: the good one with a fault.
void faulty(st::EndpointRepository& at)
{
    const auto id = hrpc::endpoint_id_of_name(hrpc::DESCRIBE_INTERFACE);
    if (options.describe == "no") return at.remove_handler(id);
    auto good = *at.get_handler(id);
    static int asked = 0;
    at.add_handler(id, [good](ContextP ctx) -> Expected<hrpc::Response> {
        const auto& how = options.describe;
        LOGOS_TRY(const auto p, ctx->request().expect(hrpc::Request::PARAMETERS));
        const bool digest = bool(logos::idl::Describe__digest::view(p));
        if (how == "never") while (!stopping) fibers::this_fiber::sleep_for(std::chrono::milliseconds(20));
        if (how == "cut") ctx->session()->terminate("told so");
        if (digest && how == "undigested") return make_error(ErrorCode::UNSUPPORTED, "no such method");
        LOGOS_TRY(auto rs, good(ctx));
        const auto with = [&](std::span<const uint8_t> b) -> Expected<hrpc::Response> {
            auto doc = acme::service::document();
            auto map = acme::service::must(doc.make_root_tiny_map(hrpc::Response::FIELDS));
            hrpc::Response r(map);
            r.set_status_code(hrpc::StatusCode::OK);
            r.set_result(acme::service::must(logos::idl::Wire<std::span<const uint8_t>>::make(doc.holder(), b)));
            return r;
        };
        // Another digest each time: that of nothing it has.
        if (digest && how == "lies") return with(Bytes(32, uint8_t(++asked)));
        // Another description each time.
        if (how == "other") {
            asked++;
            if (digest) return with(Bytes(32, uint8_t(asked)));
            LOGOS_TRY(const auto reply, hrpc::interface_reply(rs));
            LOGOS_TRY(auto d, hrpc::described(reply));
            d->resize(d->size() + 8 * size_t(asked));      // the image goes on after its end
            return with(*d);
        }
        return rs;
    });
}

void serve(PoolSharedPtr<st::Server> server)
{
    value_or_terminate(server->listen());
    fibers::fiber([server] {
        while (true) {
            auto s = server->new_session();
            if (!s) return;
            sessions++;
            fibers::fiber([s = *s] {
                (void)s->handle_messages();
                const auto it = objects.find(s.get());
                if (it == objects.end()) return;
                given += it->second->given;
                back += it->second->back;
                ended += it->second->held();
                strange += it->second->strange;
                objects.erase(it);
            }).detach();
        }
    }).detach();
}

int run()
{
    std::ifstream in(std::string(ACME_DIR) + "/acme.desc", std::ios::binary);
    const Bytes description(std::istreambuf_iterator<char>(in), {});
    auto endpoints = st::EndpointRepository::make();
    hrpc::serve_interfaces(*endpoints, {{"acme.Bank", description, answer}, {"acme.Kinds", description, answer}, {"acme.Talk", description, talk}, {"acme.Store", description, store}});
    endpoints->set_default_handler(object);
    if (!options.describe.empty()) faulty(*endpoints);

    std::vector<PoolSharedPtr<st::Server>> servers;
    const auto start = [&](auto server) {
        servers.push_back(PoolSharedPtr<st::Server>(value_or_terminate(std::move(server))));
        serve(servers.back());
    };
    const auto tls = [&](std::string alpn, http::TlsVersion least) {
        http::TlsServerConfig c;
        c.certificate = {options.pki + "/localhost.pem", options.pki + "/localhost.key"};
        c.alpn = {std::move(alpn)};
        c.min_version = least;
        if (options.clients) c.client_ca_file = options.pki + "/ca.pem";
        return value_or_terminate(http::TlsContext::server(c));
    };
    if (options.port) {
        auto c = hrpc::TCPServerSocketConfig::of_host("127.0.0.1", uint16_t(options.port));
        c.set_max_concurrent_calls(uint64_t(options.calls));
        start(rh::make_tcp_server(c, endpoints));
    }
    for (const auto& [port, kind]: {std::pair(options.h2c, 0), std::pair(options.h2, 1), std::pair(options.h3, 2)}) {
        if (!port) continue;
        rh::HttpServerConfig c;
        c.http.address = reactor::IPAddress(127, 0, 0, 1);
        c.http.port = uint16_t(port);
        c.session.max_concurrent_calls = uint64_t(options.calls);
        if (kind == 1) c.http.tls = tls("h2", http::TlsVersion::TLS_1_2);
        if (kind == 2) {
            c.http.http3.enabled = true;
            c.http.http3.tls = tls("h3", http::TlsVersion::TLS_1_3);
        }
        start(rh::make_http_server(std::move(c), endpoints));
    }
#ifdef MSQLD_HRPC_QUIC
    if (options.quic) {
        rh::QuicServerConfig c;
        c.quic.address = reactor::IPAddress(127, 0, 0, 1);
        c.quic.port = uint16_t(options.quic);
        c.quic.tls = tls(std::string(rh::HRPC_QUIC_ALPN), http::TlsVersion::TLS_1_3);
        start(rh::make_quic_server(std::move(c), endpoints));
    }
#endif
    std::printf("ready\n");
    std::fflush(stdout);
    while (!stopping) fibers::this_fiber::sleep_for(std::chrono::milliseconds(50));
    for (auto& s: servers) (void)s->stop(std::chrono::milliseconds(200));
    return 0;
}

}

int main(int argc, char** argv)
{
    for (int i = 1; i < argc; i++) {
        const std::string_view a = argv[i];
        const auto value = [&] { return i + 1 < argc ? std::string_view(argv[++i]) : std::string_view(); };
        if (a == "--port") options.port = int(number(value()));
        else if (a == "--h2c") options.h2c = int(number(value()));
        else if (a == "--h2") options.h2 = int(number(value()));
        else if (a == "--h3") options.h3 = int(number(value()));
        else if (a == "--quic") options.quic = int(number(value()));
        else if (a == "--pki") options.pki = std::string(value());
        else if (a == "--clients") options.clients = true;
        else if (a == "--mute") options.mute = true;
        else if (a == "--describe") options.describe = std::string(value());
        else if (a == "--calls") options.calls = int(number(value()));
        else {
            std::fprintf(stderr, "msqld_test_service: %s?\n", argv[i]);
            return 2;
        }
    }
    argc = 1;
    std::signal(SIGTERM, [](int) { stopping = true; });
    std::signal(SIGINT, [](int) { stopping = true; });
    InitMemoriaCoreExplicit();
    if (!options.pki.empty()) {
        value_or_terminate(http::init_tls());
        value_or_terminate(http::tests::make_pki(options.pki));
    }
    return reactor::Application::run(argc, argv, [&]() -> int {
        reactor::ShutdownOnScopeExit end;
        int r = 1;
        reactor::in_fiber([&] { r = run(); }).join().get();
        return r;
    });
}
