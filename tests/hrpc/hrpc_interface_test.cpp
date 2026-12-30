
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
// Logos's interfaces over HRPC (memoria/hrpc/interface.hpp): commands and replies both ways, what a server
// tells of its interfaces, what a caller tells of itself; and what a caller that does not wait for ever
// needs: Session::ready(), call()'s `go`, a limit for connecting.

#include "hrpc_tests_common.hpp"
#include "hrpc_test_transport.hpp"

#include <logos/writ/image_check.hpp>
#include <memoria/core/tools/sha256.hpp>
#include <memoria/fibers/alarm.hpp>
#include <memoria/hrpc/interface.hpp>
#include <memoria/reactor/hrpc/tcp.hpp>
#include <memoria/reactor/reactor.hpp>
#include <memoria/reactor/socket.hpp>

#include <logos/writ/clone.hpp>

#include <chrono>
#include <cstdio>
#include <string>
#include <vector>

#include <arpa/inet.h>
#include <sys/socket.h>
#include <unistd.h>

using namespace memoria;
using namespace memoria::hrpc;
using namespace std::chrono_literals;

namespace {

using Clock = std::chrono::steady_clock;

// A document that is a text of `n` bytes.
InterfaceImage text_of(size_t n)
{
    auto doc = *logos::writ::WritCtr::make(64);
    doc.set_root(*logos::writ::make_str_in(doc.arena(), std::string(n, 'x')));
    auto packed = *logos::writ::compactify(doc);
    return InterfaceImage(packed.blob_data(), packed.blob_data() + packed.blob_size());
}

InterfaceImage logos_null()
{
    const auto packed = *logos::writ::compactify_root(logos::writ::AnyVal{});
    return InterfaceImage(packed.blob_data(), packed.blob_data() + packed.blob_size());
}

// A command: a record with a text of `n` bytes.
InterfaceImage command_of(size_t n)
{
    auto doc = *logos::writ::WritCtr::make(64);
    auto map = *doc.make_tiny_map_view(2);
    memoria::hrpc::detail::writ_must(map.put_str(1, std::string(n, 'x')), "put");
    doc.set_root(map.to_anyval());
    auto packed = *logos::writ::compactify(doc);
    return InterfaceImage(packed.blob_data(), packed.blob_data() + packed.blob_size());
}

// A command with `n` arrays in one another.
InterfaceImage deep_command(int n)
{
    using memoria::hrpc::detail::writ_must;
    auto doc = *logos::writ::WritCtr::make(size_t(n) * 64 + 4096);
    auto map = *doc.make_tiny_map_view(2);
    auto inner = *doc.make_array(1);
    for (int i = 1; i < n; i++) {
        auto outer = *doc.make_array(1);
        writ_must(outer.push_back(inner.to_anyval()), "push");
        inner = std::move(outer);
    }
    writ_must(map.put(1, inner.to_anyval()), "put");
    doc.set_root(map.to_anyval());
    return InterfaceImage(doc.blob_data(), doc.blob_data() + doc.blob_size());
}

// A command with `n` arrays in one another, each holding the next twice: 2^(n + 1) values as a tree.
InterfaceImage ladder_command(int n)
{
    using memoria::hrpc::detail::writ_must;
    auto doc = *logos::writ::WritCtr::make(size_t(n) * 128 + 4096);
    auto map = *doc.make_tiny_map_view(2);
    auto inner = *doc.make_array(1);
    for (int i = 0; i < n; i++) {
        auto outer = *doc.make_array(2);
        writ_must(outer.push_back(inner.to_anyval()), "push");
        writ_must(outer.push_back(inner.to_anyval()), "push");
        inner = std::move(outer);
    }
    writ_must(map.put(1, inner.to_anyval()), "put");
    doc.set_root(map.to_anyval());
    return InterfaceImage(doc.blob_data(), doc.blob_data() + doc.blob_size());
}

// A command with an array that holds itself.
InterfaceImage cycle_command()
{
    using memoria::hrpc::detail::writ_must;
    auto doc = *logos::writ::WritCtr::make(4096);
    auto map = *doc.make_tiny_map_view(2);
    auto self = *doc.make_array(1);
    writ_must(self.push_back(self.to_anyval()), "push");
    writ_must(map.put(1, self.to_anyval()), "put");
    doc.set_root(map.to_anyval());
    return InterfaceImage(doc.blob_data(), doc.blob_data() + doc.blob_size());
}

struct Fixture {
    int answered = 0;
    CallerInfo from;
    PoolSharedPtr<st::Server> server;
    PoolSharedPtr<st::Session> client;
    std::vector<fibers::fiber> loops;

    explicit Fixture(uint64_t calls = 100)
    {
        auto endpoints = st::EndpointRepository::make();
        serve_interfaces(*endpoints, {{"test.Echo", text_of(100), [this](std::span<const uint8_t> command, const ContextPtr& ctx) -> Expected<InterfaceImage> {
            answered++;
            from = CallerInfo::of(ctx->request());
            if (from.action == "refuse") {
                return make_error(ErrorCode::CONFLICT, "told so");
            }
            if (from.action == "deep") {
                return deep_command(100'000);
            }
            if (from.action == "many") {
                return ladder_command(60);
            }
            while (from.action == "wait" && !ctx->is_cancelled()) {
                fibers::this_fiber::sleep_for(2ms);
            }
            return InterfaceImage(command.begin(), command.end());
        }}, {"test.Streams", text_of(100), [this](std::span<const uint8_t> command, const ContextPtr& ctx) { return streams(command, ctx); }}});
        server = require_value(make_test_server(endpoints, 0, {.max_concurrent_calls = calls}));
        require_value(server->listen());
        loops.emplace_back([this] {
            while (auto s = server->new_session()) {
                loops.emplace_back([s = *s] { ended("server", s->handle_messages()); });
            }
        });
        client = require_value(open_test_session(st::EndpointRepository::make(), test_server_port(*server)));
        loops.emplace_back([this] { ended("client", client->handle_messages()); });
    }
    ~Fixture()
    {
        (void)client->close();
        (void)server->stop(0ms);
        for (size_t i = 0; i < loops.size(); i++) {
            (void)loops[i].join();
        }
    }
    // Everything of its one `In<T>` back by its one `Out<T>`, as the action says.
    std::optional<ErrorCode> broken;          // of the last call: how its input ended, if not well
    size_t taken = 0;
    Expected<InterfaceImage> streams(std::span<const uint8_t> command, const ContextPtr& ctx)
    {
        const auto how = CallerInfo::of(ctx->request()).action;
        broken.reset();
        taken = 0;
        if (how == "none") {
            if (put_out(*ctx, 0, command)) {
                return make_error(ErrorCode::CONFLICT, "there is a stream that nobody has opened");
            }
            LOGOS_TRY_VOID(take_in(*ctx, 0));
        }
        for (;;) {
            auto m = take_in(*ctx, 0);
            if (!m) {
                broken = error_code(m.error());
                return std::unexpected(std::move(m.error()));
            }
            if (!*m) {
                break;
            }
            taken++;
            LOGOS_TRY_VOID(put_out(*ctx, 0, **m));
            if (how == "three" && taken == 3) {
                return make_error(ErrorCode::CONFLICT, "enough");
            }
        }
        return InterfaceImage(command.begin(), command.end());
    }
    // No call of these tests may end the session, which others share.
    static void ended(const char* side, const Expected<void>& r)
    {
        if (!r) {
            std::fprintf(stderr, "Interface tests: the %s's session has ended: %s\n", side, describe(r.error()).c_str());
        }
    }
    Expected<InterfaceImage> call(std::string_view interface, std::span<const uint8_t> command, const CallerInfo& by = {})
    {
        LOGOS_TRY(auto rq, interface_request(command, by));
        LOGOS_TRY(auto c, client->call(endpoint_id_of_name(interface), rq));
        LOGOS_TRY(auto rs, c->wait());
        if (rs.status_code() != StatusCode::OK) {
            return make_error(ErrorCode::CONFLICT, "{}", rs.error().description());
        }
        return interface_reply(rs);
    }
};

// A port where connect() hangs: nobody accepts, and the queue is full.
struct Full {
    std::vector<int> fds;
    uint16_t port{};
    Full()
    {
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = ::htonl(INADDR_LOOPBACK);
        socklen_t n = sizeof(a);
        const int l = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        fds.push_back(l);
        REQUIRE(::bind(l, reinterpret_cast<sockaddr*>(&a), n) == 0);
        REQUIRE(::listen(l, 0) == 0);
        REQUIRE(::getsockname(l, reinterpret_cast<sockaddr*>(&a), &n) == 0);
        port = ::ntohs(a.sin_port);
        for (int i = 0; i < 4; i++) {
            const int c = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
            (void)::connect(c, reinterpret_cast<sockaddr*>(&a), n);
            fds.push_back(c);
        }
    }
    ~Full()
    {
        for (const int f: fds) {
            ::close(f);
        }
    }
};

}

TEST_CASE( "Interface: commands, replies, and who calls" ) {
    // As Logos has it: FNV-1a from four seeds.
    CHECK(endpoint_id_of_name("a").atoms()[0] == 0xaf63dc4c8601ec8cull);
    CHECK(endpoint_id_of_name("a") != endpoint_id_of_name("b"));

    Fixture f;
    // Of any length: the request is made around the command, in its document, which grows for it.
    for (size_t n = 0; n < 700; n += n < 100 ? 1 : 37) {
        const auto command = command_of(n);
        const auto r = require_value(f.call("test.Echo", command, {std::string(n % 90, 'k'), std::chrono::milliseconds(n)}));
        REQUIRE(r == command);
        REQUIRE(f.from.action == std::string(n % 90, 'k'));
        REQUIRE(f.from.left == std::chrono::milliseconds(n));
    }
    require_value(f.call("test.Echo", command_of(5)));
    CHECK(f.from.action.empty());
    CHECK(!f.from.left);
    CHECK(f.from.user.empty());
    CHECK(!f.from.digest);
    {
        const auto digest = Sha256::hash(std::span<const uint8_t>(text_of(3)));
        const CallerInfo by{"", {}, "J\u00f6rg", digest};
        require_value(f.call("test.Echo", command_of(5), by));
        CHECK(f.from.user == by.user);
        CHECK(f.from.digest == digest);
        CHECK(!f.from.left);
    }
    const auto large = command_of(5 << 20);
    CHECK(require_value(f.call("test.Echo", large)) == large);

    CHECK(describe(f.call("test.Echo", command_of(5), {"refuse", {}}).error()).contains("told so"));
    // An interface that is not there: its ID is a hash, most often no UID256 that a document may have. Such an
    // answer ended the session once.
    for (int i = 0; i < 40; i++) {
        const auto r = f.call("test.Other" + std::to_string(i), command_of(5));
        REQUIRE(!r);
        REQUIRE(describe(r.error()).contains("no such endpoint"));
    }
    // What gives an object back.
    CHECK(released(release_command()) == 1);
    CHECK(released(release_command(1)) == 1);
    CHECK(released(release_command(70'000)) == 70'000);
    CHECK(!released(command_of(5)));
    CHECK(!released(text_of(5)));
    CHECK(!released({}));
    CHECK(require_value(f.call("test.Echo", release_command(3))) == release_command(3));
    const std::vector<uint8_t> none(12, 7);
    CHECK(error_code(interface_request(none).error()) == ErrorCode::PARSE_ERROR);
    CHECK(error_code(interface_request({}).error()) == ErrorCode::PARSE_ERROR);
    // A document that is no record is refused here: the server would end the session.
    CHECK(error_code(f.call("test.Echo", text_of(5)).error()) == ErrorCode::PARSE_ERROR);
    CHECK(require_value(f.call("test.Echo", command_of(5))) == command_of(5));
}

// A document of HRPC has 4096 levels at most. What is deeper is the application's mistake, or its caller's, and not the end of a process or of a session.
TEST_CASE( "Interface: a document nested too deep" ) {
    Fixture f;
    CHECK(f.call("test.Echo", deep_command(4000)));
    for (const int n: {4096, 100'000}) {
        const auto r = f.call("test.Echo", deep_command(n));
        REQUIRE(!r);
        CHECK(error_code(r.error()) == ErrorCode::INVALID_ARGUMENT);
        CHECK(describe(r.error()).contains("nested too deep"));
    }
    CHECK(f.answered == 1);
    const auto r = f.call("test.Echo", command_of(5), {"deep", {}});
    REQUIRE(!r);
    CHECK(describe(r.error()).contains("nested too deep"));
    CHECK(require_value(f.call("test.Echo", command_of(5))) == command_of(5));
}

// Nor are its values more than 2^24 as a tree, whatever its size, or without an end.
TEST_CASE( "Interface: a document of too many values" ) {
    if (!memoria::hrpc::detail::CountsValues<logos::writ::ImageCheckOpts>) SKIP("this Logos does not count values");
    Fixture f;
    CHECK(f.call("test.Echo", ladder_command(20)));
    CHECK(f.call("test.Echo", ladder_command(22)));
    for (const auto& command: {ladder_command(24), ladder_command(60), ladder_command(2000), cycle_command()}) {
        const auto r = f.call("test.Echo", command);
        REQUIRE(!r);
        CHECK(error_code(r.error()) == ErrorCode::INVALID_ARGUMENT);
        CHECK(describe(r.error()).contains("too many, or in a cycle"));
    }
    CHECK(f.answered == 2);
    const auto r = f.call("test.Echo", command_of(5), {"many", {}});
    REQUIRE(!r);
    CHECK(describe(r.error()).contains("too many, or in a cycle"));
    CHECK(require_value(f.call("test.Echo", command_of(5))) == command_of(5));
}

TEST_CASE( "Interface: what a server tells of its interfaces" ) {
    Fixture f;
    const auto ask = [&](const InterfaceImage& command) { return require_value(described(require_value(f.call(DESCRIBE_INTERFACE, command)))); };
    CHECK(ask(describe_command("test.Echo")) == text_of(100));
    const auto digest = Sha256::hash(std::span<const uint8_t>(text_of(100)));
    CHECK(ask(digest_command("test.Echo")) == InterfaceImage(digest.begin(), digest.end()));
    CHECK(!ask(describe_command("test.Other")));
    CHECK(!ask(digest_command("")));
    CHECK(describe(f.call(DESCRIBE_INTERFACE, command_of(3)).error()).contains("has no such method"));
    CHECK(error_code(described(text_of(3)).error()) == ErrorCode::PARSE_ERROR);
}

// A server that knows only at the call what there is.
TEST_CASE( "Interface: a handler for all the others" ) {
    auto endpoints = st::EndpointRepository::make();
    serve_interfaces(*endpoints, {{"test.One", text_of(3), [](std::span<const uint8_t> command, const ContextPtr&) -> Expected<InterfaceImage> { return InterfaceImage(command.begin(), command.end()); }}});
    std::string peer;
    endpoints->set_default_handler([&](ContextPtr ctx) -> Expected<Response> {
        peer = std::string(ctx->session()->peer());
        LOGOS_TRY(const auto command, interface_command(ctx->request()));
        if (ctx->endpoint_id() == endpoint_id_of_name("test.Two")) return interface_response(command);
        return interface_refusal(ctx->endpoint_id() == endpoint_id_of_name("test.Mine") ? HrpcErrors::DENIED : HrpcErrors::CHANGED, "not you");
    });
    const auto server = require_value(make_test_server(endpoints, 0));
    require_value(server->listen());
    std::vector<fibers::fiber> loops;
    loops.emplace_back([&] {
        while (auto s = server->new_session()) loops.emplace_back([s = *s] { (void)s->handle_messages(); });
    });
    const auto client = require_value(open_test_session(st::EndpointRepository::make(), test_server_port(*server)));
    fibers::fiber loop([&] { (void)client->handle_messages(); });
    const auto call = [&](std::string_view name) {
        return require_value(require_value(client->call(endpoint_id_of_name(name), require_value(interface_request(command_of(7)))))->wait());
    };
    CHECK(require_value(interface_reply(call("test.One"))) == command_of(7));
    CHECK(peer.empty());
    CHECK(require_value(interface_reply(call("test.Two"))) == command_of(7));
    CHECK(!peer.empty());
    for (const auto& [name, code]: {std::pair("test.Mine", HrpcErrors::DENIED), std::pair("test.Else", HrpcErrors::CHANGED)}) {
        const auto r = call(name);
        REQUIRE(r.status_code() == StatusCode::ERROR);
        CHECK(r.error().type() == ErrorType::HRPC);
        CHECK(r.error().get(HrpcError::CODE)->as_i64() == int64_t(code));
        CHECK(r.error().description() == "not you");
    }
    (void)client->close();
    (void)server->stop(0ms);
    (void)loop.join();
    for (size_t i = 0; i < loops.size(); i++) (void)loops[i].join();
}

TEST_CASE( "Interface: streams" ) {
    Fixture f;
    const auto id = endpoint_id_of_name("test.Streams");
    const auto begin = [&](std::string_view how, InterfaceStreams s = {1, 1}) {
        return require_value(f.client->call(id, require_value(interface_request(command_of(9), {std::string(how), {}}, s))));
    };
    // Of any length and number, in their order, and the answer after them.
    {
        auto c = begin("");
        fibers::fiber gives([&] {
            for (size_t i = 0; i < 500; i++) {
                require_value(c->output_channel(0)->push(require_value(interface_message(text_of(i * 7)))));
            }
            require_value(c->output_channel(0)->push(require_value(interface_message(logos_null()))));
            require_value(c->output_channel(0)->close());
        });
        const auto from = c->input_channel(0);
        Message m;
        for (size_t i = 0; i < 500; i++) {
            REQUIRE(require_value(from->pop(m)));
            REQUIRE(require_value(interface_image(m)) == text_of(i * 7));
        }
        REQUIRE(require_value(from->pop(m)));
        CHECK(require_value(interface_image(m)) == logos_null());
        CHECK(!require_value(from->pop(m)));
        CHECK(from->ready());
        CHECK(require_value(interface_reply(require_value(c->wait()))) == command_of(9));
        CHECK(!f.broken.has_value());
        gives.join().get();
    }
    // ready(): a message, or the end.
    {
        auto c = begin("");
        const auto from = c->input_channel(0);
        CHECK(!from->ready());
        require_value(c->output_channel(0)->push(require_value(interface_message(text_of(3)))));
        for (int i = 0; i < 1000 && !from->ready(); i++) {
            fibers::this_fiber::sleep_for(2ms);
        }
        CHECK(from->ready());
        Message m;
        REQUIRE(require_value(from->pop(m)));
        CHECK(!from->ready());
        require_value(c->output_channel(0)->close());
        CHECK(!require_value(from->pop(m)));
        CHECK(from->ready());
        require_value(c->wait());
    }
    // A handler that fails closes its stream as one that does not: only the answer tells.
    {
        auto c = begin("three");
        const auto from = c->input_channel(0);
        for (int i = 0; i < 3; i++) {
            require_value(c->output_channel(0)->push(require_value(interface_message(text_of(3)))));
        }
        Message m;
        for (int i = 0; i < 3; i++) {
            REQUIRE(require_value(from->pop(m)));
        }
        CHECK(!require_value(from->pop(m)));
        const auto rs = require_value(c->wait());
        CHECK(rs.status_code() != StatusCode::OK);
        CHECK(rs.error().description().contains("enough"));
    }
    // A caller that leaves: the service's input breaks off, and does not end well.
    {
        auto c = begin("");
        require_value(c->output_channel(0)->push(require_value(interface_message(text_of(3)))));
        Message m;
        REQUIRE(require_value(c->input_channel(0)->pop(m)));
        require_value(c->input_channel(0)->close());
        require_value(c->cancel());
        (void)c->wait();
        REQUIRE(f.broken.has_value());
        CHECK((*f.broken == ErrorCode::CLOSED));
        CHECK(f.taken == 1);
    }
    // Streams that the caller has not opened, and an interface that is not there.
    CHECK(describe(f.call("test.Streams", command_of(5), {"none", {}}).error()).contains("the caller gives no stream 0"));
    {
        auto c = require_value(f.client->call(endpoint_id_of_name("test.Nothing"), require_value(interface_request(command_of(9), {}, {1, 1}))));
        Message m;
        CHECK(!require_value(c->input_channel(0)->pop(m)));
        CHECK(require_value(c->wait()).status_code() != StatusCode::OK);
    }
    CHECK(require_value(f.call("test.Echo", command_of(5))) == command_of(5));
}

TEST_CASE( "Session: ready() and a call given up before it goes" ) {
    Fixture f(1);
    require_value(f.client->ready());
    const auto id = endpoint_id_of_name("test.Echo");
    const auto rq = require_value(interface_request(command_of(5)));
    int asked = 0;
    auto r = f.client->call(id, rq, {}, {}, [&] { asked++; return false; });
    REQUIRE(!r);
    CHECK(error_code(r.error()) == ErrorCode::REFUSED);
    CHECK(asked == 1);
    // One waits for its place while another runs; it is asked when it has got it, not before.
    auto first = require_value(f.client->call(id, require_value(interface_request(command_of(5), {"wait", {}}))));
    fibers::fiber second([&] { r = f.client->call(id, rq, {}, {}, [&] { asked++; return false; }); });
    fibers::this_fiber::sleep_for(50ms);
    if (!test_transport().is_quic()) {        // there a place is a stream, waited for after `go`
        CHECK(asked == 1);
    }
    require_value(first->cancel());
    (void)first->wait();
    (void)second.join();
    CHECK(asked == 2);
    CHECK(!r);
    // Neither has taken the place with it, and nothing of them has gone.
    CHECK(require_value(f.call("test.Echo", command_of(5))) == command_of(5));
    CHECK(f.answered == 2);
}

TEST_CASE( "Session: a peer that says nothing" ) {
    const Full full;
    const auto began = Clock::now();
    const auto took = [&] { return Clock::now() - began; };
    auto s = reactor::ClientSocket::create(reactor::IPAddress(127, 0, 0, 1), full.port, 100ms);
    REQUIRE(!s);
    CHECK(error_code(s.error()) == ErrorCode::IO);
    CHECK(describe(s.error()).contains("no answer in 100 ms"));
    CHECK(took() >= 100ms);
    auto c = TCPClientSocketConfig::of_host("127.0.0.1", full.port);
    CHECK(c.connect_timeout() == 0ms);
    c.set_connect_timeout(100ms);
    CHECK(!reactor::hrpc::open_tcp_session(c, st::EndpointRepository::make()));
    CHECK(took() < 5s);

    // It has taken the connection, and says nothing: ready() ends with the session.
    const int l = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = ::htonl(INADDR_LOOPBACK);
    socklen_t n = sizeof(a);
    REQUIRE(::bind(l, reinterpret_cast<sockaddr*>(&a), n) == 0);
    REQUIRE(::listen(l, 5) == 0);
    REQUIRE(::getsockname(l, reinterpret_cast<sockaddr*>(&a), &n) == 0);
    auto silent = require_value(reactor::hrpc::open_tcp_session(TCPClientSocketConfig::of_host("127.0.0.1", ::ntohs(a.sin_port)), st::EndpointRepository::make()));
    fibers::fiber loop([&] { (void)silent->handle_messages(); });
    {
        const fibers::Alarm alarm(50ms, [&] { silent->terminate("it says nothing"); });
        auto ready = silent->ready();
        REQUIRE(!ready);
        CHECK(alarm.rung());
        CHECK(error_code(ready.error()) == ErrorCode::CLOSED);
    }
    (void)loop.join();
    ::close(l);
}

TEST_CASE( "Alarm: rings once, or not at all" ) {
    int rung = 0;
    {
        fibers::Alarm a(10ms, [&] { rung++; });
        fibers::this_fiber::sleep_for(40ms);
        CHECK(a.rung());
        CHECK(rung == 1);
        fibers::Alarm never(0ms, [&] { rung++; });
        fibers::Alarm early(10s, [&] { rung++; });
        fibers::this_fiber::sleep_for(10ms);
        CHECK(!never.rung());
    }
    CHECK(rung == 1);
}
