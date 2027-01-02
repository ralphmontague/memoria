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


// Shards on several servers that are connected by HRPC (docs/shard-copies-design.md, SC-b).

#include <memoria/actors/hrpc_links.hpp>
#include <memoria/actors/shards.hpp>

#include "../../dsl-engine/actors/links/wire.hpp"

#include <memoria/core/error_adapters.hpp>
#include <memoria/reactor/application.hpp>
#ifdef MEMORIA_LINKS_QUIC
#include <memoria/quic/tls.hpp>

#include "certificates.hpp"
#endif

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <mutex>
#include <random>
#include <set>
#include <thread>

#include <arpa/inet.h>
#include <csignal>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

using namespace memoria;
using namespace memoria::actors;
using namespace std::chrono_literals;
using Catch::Matchers::ContainsSubstring;
using circuit::PackReader;
using circuit::PackWriter;
using replication::Entries;
using Kind = replication::Message::Kind;
namespace fs = std::filesystem;

#ifdef __SANITIZE_ADDRESS__
// A reactor's thread keeps one for all its TCP sessions, as long as it lives (runtimes/reactor/reactor/hrpc/tcp.cpp, ReadWatches).
extern "C" const char* __lsan_default_suppressions();
extern "C" const char* __lsan_default_suppressions() { return "leak:TCPMessageProviderBase::start_watch\n"; }
#endif

namespace {

template <typename T>
T must(Expected<T> v)
{
    INFO((v ? std::string() : std::string(v.error().message())));
    REQUIRE(v);
    return std::move(*v);
}
void must(Expected<void> v)
{
    INFO((v ? std::string() : std::string(v.error().message())));
    REQUIRE(v);
}

// The process's reactor, whose two threads have the connections.
void reactor_runs()
{
    static const auto app = [] {
        std::signal(SIGPIPE, SIG_IGN);
#ifdef MEMORIA_LINKS_QUIC
        must(quic::init_tls());
#endif
        reactor::Application::Settings s;
        s.threads = 2;
        auto a = std::make_unique<reactor::Application>(s);
        a->start_engines(true);
        return a;
    }();
    static struct Stops { ~Stops() { app->stop(); } } stops;
}

bool in(std::chrono::milliseconds time, auto&& what)
{
    const auto till = std::chrono::steady_clock::now() + time;
    while (!what()) {
        if (std::chrono::steady_clock::now() > till) return false;
        std::this_thread::sleep_for(1ms);
    }
    return true;
}

// Ports that nobody has now. The system gives those from 32768 on to whoever connects, also between this and the open of a server here. These are below, in blocks
// of 100: a process of the tests has a block to itself while it lives, by a socket at the block's first port, which it keeps.
std::vector<uint16_t> ports(size_t n)
{
    static const uint32_t block = [] {
        for (uint32_t i = 0; i < 120; i++) {
            const uint32_t b = 20'000 + (uint32_t(::getpid()) + i) % 120 * 100;
            const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
            sockaddr_in a{};
            a.sin_family = AF_INET;
            a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            a.sin_port = htons(uint16_t(b));
            if (::bind(fd, reinterpret_cast<const sockaddr*>(&a), sizeof(a)) == 0) return b;
            ::close(fd);
        }
        FAIL("no block of ports is free");
        return 0u;
    }();
    static uint32_t next = 0;
    std::vector<int> all;
    std::vector<uint16_t> ports;
    for (int tries = 0; ports.size() < n; tries++) {
        REQUIRE(tries < 1000);
        const uint16_t port = uint16_t(block + 1 + next++ % 99);
        const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        a.sin_port = htons(port);
        all.push_back(fd);
        const int udp = ::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
        all.push_back(udp);
        if (::bind(fd, reinterpret_cast<const sockaddr*>(&a), sizeof(a)) == 0 && ::bind(udp, reinterpret_cast<const sockaddr*>(&a), sizeof(a)) == 0) ports.push_back(port);
    }
    for (const int fd: all) ::close(fd);
    return ports;
}

// Whether the links of this test have certificates. All tests of what a link does run with both kinds.
bool certified = false;
#ifdef MEMORIA_LINKS_QUIC
#define BOTH_KINDS() certified = GENERATE(false, true); CAPTURE(certified)

// The authority of the tests' group and the certificates of its servers, node-1 to node-5. A process that a test starts has those of the test.
struct Keys {
    fs::path dir;
    bool mine{true};
    std::unique_ptr<tests::Authority> group;
    Keys()
    {
        if (const char* const given = std::getenv("MEMORIA_LINKS_KEYS")) {
            dir = given;
            mine = false;
            return;
        }
        dir = fs::temp_directory_path() / std::format("memoria-links-keys-{}", ::getpid());
        fs::remove_all(dir);
        fs::create_directories(dir);
        group = std::make_unique<tests::Authority>(dir, "group");
        for (int i = 1; i <= 5; i++) group->sign(std::format("node-{}", i), {.names = std::format("DNS:node-{}", i)});
    }
    ~Keys() { if (mine) fs::remove_all(dir); }
    std::string file(const std::string& name) const { return (dir / name).string(); }
};
Keys& keys()
{
    static Keys all;
    return all;
}
#else
#define BOTH_KINDS() certified = false
#endif

void certify(HrpcLinks::Settings& s)
{
#ifdef MEMORIA_LINKS_QUIC
    s.plain = false;
    s.authority = keys().file("group.crt");
    s.certificate = keys().file(std::format("node-{}.crt", s.self));
    s.key = keys().file(std::format("node-{}.key", s.self));
#else
    (void)s;
#endif
}
HrpcLinks::Address at_port(uint64_t server, uint16_t port) { return {"127.0.0.1", port, certified ? std::format("node-{}", server) : ""}; }

HrpcLinks::Settings settings(uint64_t self, const std::vector<uint16_t>& ports)
{
    HrpcLinks::Settings s;
    s.group = "a test";
    s.self = self;
    s.shards = 4;
    for (size_t i = 0; i < ports.size(); i++) s.servers[i + 1] = at_port(i + 1, ports[i]);
    s.plain = true;
    if (certified) certify(s);
    s.build = "this one";
    s.pause = 20ms;
    s.longest = 100ms;
    return s;
}

std::shared_ptr<Entries> entries(std::mt19937_64& dice, size_t n, size_t most)
{
    auto all = std::make_shared<Entries>();
    std::vector<size_t> sizes;
    for (size_t i = 0; i < n; i++) {
        sizes.push_back(dice() % 8 ? dice() % 200 : dice() % (most + 1));
        for (size_t k = 0; k < sizes.back(); k++) all->owned.push_back(uint8_t(dice()));
    }
    size_t at = 0;
    for (const size_t size: sizes) {
        Entries::One e;
        e.kind = uint8_t(dice());
        e.flags = uint8_t(dice());
        e.txn = dice() >> (dice() % 64);
        e.bytes = std::span(all->owned).subspan(at, size);
        at += size;
        all->list.push_back(e);
    }
    return all;
}

replication::Message any(std::mt19937_64& dice, size_t most = 5000)
{
    replication::Message m;
    m.kind = Kind(dice() % (uint64_t(Kind::PIECE_ANSWER) + 1));
    for (uint64_t* const n: {&m.term, &m.index, &m.index_term, &m.confirmed, &m.last, &m.round, &m.opening}) *n = dice() % 4 ? dice() >> (dice() % 64) : 0;
    m.yes = dice() % 2;
    m.whole = dice() % 2;
    for (size_t n = dice() % 4; n; n--) m.terms.push_back({dice() >> (dice() % 64), dice()});
    for (size_t n = dice() % 3; n; n--) {
        replication::MembersAt at;
        at.index = dice() % 1000;
        for (size_t k = dice() % 5; k; k--) at.members.voters.push_back(dice() % 100);
        for (size_t k = dice() % 3; k; k--) at.members.learners.push_back(dice());
        m.members.push_back(at);
    }
    if (m.kind == Kind::STATE || m.kind == Kind::PIECE || (m.kind == Kind::ENTRIES && dice() % 2)) {
        const auto all = entries(dice, 1 + dice() % 6, most);
        if (m.kind == Kind::ENTRIES) m.count = all->list.size();
        m.data = all;
    }
    return m;
}

std::string text(const replication::Message& m)
{
    std::string s = std::format("{} {} {} {} {} {} {} {} {} {} {}", int(m.kind), m.term, m.index, m.index_term, m.count, m.confirmed, m.last, m.round, m.opening, m.yes, m.whole);
    for (const auto& t: m.terms) s += std::format(" t{}:{}", t.index, t.term);
    for (const auto& at: m.members) {
        s += std::format(" m{}", at.index);
        for (const uint64_t v: at.members.voters) s += std::format(" v{}", v);
        for (const uint64_t v: at.members.learners) s += std::format(" l{}", v);
    }
    if (m.data) for (const auto& e: static_cast<const Entries*>(m.data.get())->list) {
        s += std::format(" e{} {} {} {} ", e.kind, e.flags, e.txn, e.bytes.size());
        s.append(e.bytes.begin(), e.bytes.end());
    }
    return s;
}

// What comes to a server.
struct Got {
    std::mutex lock;
    std::vector<std::pair<uint64_t, replication::Message>> all;
    Links::Take take()
    {
        return [this](uint64_t shard, replication::Message m) {
            const std::lock_guard guard(lock);
            all.emplace_back(shard, std::move(m));
        };
    }
    std::vector<std::tuple<uint64_t, uint64_t, actors::Bytes>> notes;     // from whom, for which shard
    Links::Hear hear()
    {
        return [this](uint64_t from, uint64_t shard, actors::Bytes note) {
            const std::lock_guard guard(lock);
            notes.emplace_back(from, shard, std::move(note));
        };
    }
    size_t size()
    {
        const std::lock_guard guard(lock);
        return all.size();
    }
    size_t heard()
    {
        const std::lock_guard guard(lock);
        return notes.size();
    }
};

}

TEST_CASE("messages of groups in a batch, and damaged ones", "[links]")
{
    std::mt19937_64 dice(17);
    for (int round = 0; round < 300; round++) {
        PackWriter w;
        std::vector<std::string> sent, got;
        size_t size = 0;
        for (size_t n = dice() % 6; n; n--) {
            const uint64_t shard = dice() % 100;
            if (dice() % 4 == 0) {
                actors::Bytes note(dice() % 50);
                for (uint8_t& b: note) b = uint8_t(dice());
                wire::pack_note(w, shard, note);
                size += note.size() + 16;
                sent.push_back(std::format("{}: {}", shard, std::string(note.begin(), note.end())));
                continue;
            }
            const auto m = any(dice);
            wire::pack(w, shard, m);
            size += wire::size_of(m);
            sent.push_back(std::format("{} {}", shard, text(m)));
        }
        const auto give = [&](uint64_t shard, replication::Message&& m) { got.push_back(std::format("{} {}", shard, text(m))); };
        const auto tell = [&](uint64_t shard, actors::Bytes&& note) { got.push_back(std::format("{}: {}", shard, std::string(note.begin(), note.end()))); };
        REQUIRE(wire::unpack(w.out, give, tell));
        REQUIRE(got == sent);
        CHECK(w.out.size() <= size + 200);
        // Whatever comes instead: what is given is whole, and nothing is read that is not there.
        for (int k = 0; k < 20 && !w.out.empty(); k++) {
            std::vector<uint8_t> bad(w.out.begin(), w.out.begin() + ptrdiff_t(dice() % w.out.size()));
            bad.shrink_to_fit();
            for (size_t n = dice() % 4; n && !bad.empty(); n--) bad[dice() % bad.size()] = uint8_t(dice());
            (void)wire::unpack(bad, [&](uint64_t, replication::Message&& m) {
                const size_t n = m.data ? static_cast<const Entries*>(m.data.get())->list.size() : 0;
                if (m.kind == Kind::ENTRIES) REQUIRE(n == m.count);
                (void)text(m);
            }, [](uint64_t, actors::Bytes&&) {});
        }
        if (!sent.empty()) {
            got.clear();
            CHECK_FALSE(wire::unpack(std::span(w.out).first(w.out.size() - 1), give, tell));
            CHECK(got == std::vector(sent.begin(), sent.end() - 1));
        }
    }
    // A kind that there is not, a flag.
    for (const auto& [at, byte]: {std::pair<size_t, uint8_t>(1, uint8_t(Kind::PIECE_ANSWER) + 1), {1, 200}, {2, 8}, {2, 128}}) {
        PackWriter w;
        wire::pack(w, 1, replication::Message());
        CHECK(wire::unpack(w.out, [](uint64_t, replication::Message&&) {}, [](uint64_t, actors::Bytes&&) {}));
        w.out[at] = byte;
        CHECK_FALSE(wire::unpack(w.out, [](uint64_t, replication::Message&&) { FAIL("it was given"); }, [](uint64_t, actors::Bytes&&) { FAIL("it was given"); }));
    }
    // A hello.
    wire::Hello h{3, "a group", 1, 2, 24, "a build", "db1.lab", 6000};
    const auto bytes = h.bytes();
    const auto back = wire::Hello::of(bytes, 3);
    REQUIRE(back);
    CHECK(std::tuple(back->version, back->group, back->from, back->to, back->shards, back->build) == std::tuple(3, "a group", 1, 2, 24, "a build"));
    CHECK(wire::Hello::of(bytes, 4)->version == 3);
    for (size_t n = 0; n < bytes.size(); n++) CHECK_FALSE(wire::Hello::of(std::span(bytes).first(n), 3));
}

TEST_CASE("servers that are not of one group", "[links]")
{
    reactor_runs();
    BOTH_KINDS();
    const auto at = ports(2);
    Got got;
    const auto one = must(HrpcLinks::make(settings(1, at)));
    must(one->start(got.take(), got.hear()));
    const auto refused = [&](auto&& other) {
        auto s = settings(2, at);
        other(s);
        const auto two = must(HrpcLinks::make(s));
        const uint64_t before = one->stats().refused;
        must(two->start(got.take(), got.hear()));
        REQUIRE(in(10s, [&] { return two->stats().refused >= 1 && one->stats().refused > before; }));
        CHECK(in(5s, [&] { return !two->connected(1); }));
        two->send(0, [] { replication::Message m; m.from = 2; m.to = 1; return m; }());
        const std::string why = two->stats().why;
        two->stop();
        return why;
    };
    CHECK_THAT(refused([](auto& s) { s.group = "another"; }), ContainsSubstring("\"a test\"") && ContainsSubstring("\"another\""));
    CHECK_THAT(refused([](auto& s) { s.shards = 5; }), ContainsSubstring("shards"));
    CHECK_THAT(refused([](auto& s) { s.build = "that one"; }), ContainsSubstring("different builds") && ContainsSubstring("that one") && ContainsSubstring("this one"));
    CHECK_THAT(refused([](auto& s) {
        s.self = 3;
        s.servers[3] = at_port(3, s.servers[2].port);
        s.servers.erase(2);
        if (certified) certify(s);
    }), ContainsSubstring("the server 3 is not one of the group") || ContainsSubstring("the server 2 is called, and this is the server 3"));
    CHECK(got.size() == 0);
    // Tried again and again, it is said once on each side.
    const fs::path file = fs::temp_directory_path() / std::format("memoria-links-said-{}", ::getpid());
    std::fflush(stderr);
    const int out = ::dup(2), to = ::open(file.c_str(), O_CREAT | O_TRUNC | O_RDWR, 0600);
    ::dup2(to, 2);
    {
        auto s = settings(2, at);
        s.group = "one more";
        const auto two = must(HrpcLinks::make(s));
        must(two->start(got.take(), got.hear()));
        const bool often = in(10s, [&] { return two->stats().refused >= 4 && one->stats().refused >= 8; });
        two->stop();
        std::fflush(stderr);
        ::dup2(out, 2);
        CHECK(often);
    }
    std::string said(size_t(::lseek(to, 0, SEEK_END)), ' ');
    REQUIRE(::pread(to, said.data(), said.size(), 0) == ssize_t(said.size()));
    ::close(to);
    ::close(out);
    fs::remove(file);
    INFO(said);
    CHECK_THAT(said, ContainsSubstring("one more"));
    CHECK(std::ranges::count(said, '\n') <= 4);              // each tells what it hears as the one that calls, and as the one that is called
    // The right one comes in the end.
    const auto two = must(HrpcLinks::make(settings(2, at)));
    must(two->start(got.take(), got.hear()));
    CHECK(in(10s, [&] { return two->connected(1) && one->connected(2); }));

    const auto bad = [&](auto&& other) {
        auto s = settings(1, at);
        other(s);
        const auto l = HrpcLinks::make(s);
        return l ? std::string("no error") : std::string(l.error().message());
    };
    CHECK_THAT(bad([](auto& s) { s.plain = false; s.certificate = s.key = s.authority = ""; }), ContainsSubstring("are not protected"));
    CHECK_THAT(bad([](auto& s) { s.self = 7; }), ContainsSubstring("all addresses"));
    CHECK_THAT(bad([](auto& s) { s.group = ""; }), ContainsSubstring("group's name"));
    CHECK_THAT(bad([](auto& s) { s.servers[2].host = "10.0.0.256"; }), ContainsSubstring("no IPv4 address"));
    // A name, and nothing says where this server itself listens, though whoever comes is believed.
    CHECK_THAT(bad([](auto& s) { s.servers[1].host = "a.b"; }), ContainsSubstring(certified ? "no error" : "the address to listen at has to be said"));
    CHECK_THAT(bad([](auto& s) { s.listen = "a.b"; }), ContainsSubstring("the address to listen at, \"a.b\", is no IPv4 address"));
    // A port that somebody has.
    const auto again = must(HrpcLinks::make(settings(1, at)));
    CHECK_FALSE(again->start(got.take(), got.hear()));
    CHECK_THAT(build_of_this_program(), ContainsSubstring("program ") && ContainsSubstring("a turn of version") && ContainsSubstring("glibc") && !ContainsSubstring("unknown"));
}

TEST_CASE("what is sent comes in its order, over a connection that is there", "[links]")
{
    reactor_runs();
    BOTH_KINDS();
    const auto at = ports(3);
    std::array<Got, 3> got;
    std::array<std::shared_ptr<HrpcLinks>, 3> links;
    const auto open = [&](size_t i, size_t waiting = 64 << 20) {
        auto s = settings(i + 1, at);
        s.waiting = waiting;
        links[i] = must(HrpcLinks::make(s));
        must(links[i]->start(got[i].take(), got[i].hear()));
    };
    for (size_t i = 0; i < 3; i++) open(i);
    const auto all = [&] { for (uint64_t i = 0; i < 3; i++) for (uint64_t k = 1; k <= 3; k++) if (k != i + 1 && !links[i]->connected(k)) return false; return true; };
    REQUIRE(in(10s, all));

    // From many threads, each its own order.
    std::vector<std::thread> threads;
    constexpr uint64_t EACH = 3000;
    std::array<std::vector<std::string>, 4> sent;
    for (uint64_t shard = 0; shard < 4; shard++) threads.emplace_back([&, shard] {
        std::mt19937_64 dice(shard);
        for (uint64_t n = 0; n < EACH; n++) {
            auto m = any(dice, n % 500 ? 3000 : 3 << 20);
            sent[shard].push_back(text(m));
            m.from = 1;
            m.to = 2;
            links[0]->send(shard, std::move(m));
            if (n % 100 == 0) std::this_thread::sleep_for(1ms);
        }
    });
    for (auto& t: threads) t.join();
    REQUIRE(in(30s, [&] { return got[1].size() == 4 * EACH; }));
    CHECK(got[2].size() == 0);
    std::array<std::vector<std::string>, 4> came;
    for (const auto& [shard, m]: got[1].all) {
        REQUIRE((m.from == 1 && m.to == 2));
        came[shard].push_back(text(m));
    }
    CHECK(came == sent);
    const auto stats = links[0]->stats();
    CHECK(stats.lost == 0);
    CHECK(stats.messages == 4 * EACH);
    CHECK(stats.batches < stats.messages);
    CHECK(links[1]->stats().came == 4 * EACH);

    // To nobody, to a shard that is not there.
    replication::Message m;
    m.from = 1;
    m.to = 9;
    links[0]->send(0, m);
    CHECK(links[0]->stats().lost == 1);
    m.to = 3;
    links[0]->send(4, m);
    links[0]->send(3, m);
    CHECK(in(5s, [&] { return got[2].size() == 1; }));
    std::this_thread::sleep_for(20ms);
    CHECK(got[2].size() == 1);

    // Notes, among messages, and of any size.
    std::vector<std::tuple<uint64_t, uint64_t, actors::Bytes>> told;
    {
        std::mt19937_64 dice(5);
        const uint64_t before = links[0]->stats().lost;
        for (int n = 0; n < 500; n++) {
            actors::Bytes note(n % 100 ? dice() % 3000 : 3 << 20);
            for (uint8_t& b: note) b = uint8_t(dice());
            told.emplace_back(1, dice() % 4, note);
            links[0]->tell(3, std::get<1>(told.back()), std::move(note));
            if (n % 3 == 0) links[0]->send(1, m);
        }
        links[0]->tell(3, 4, actors::Bytes(1));         // there is no such shard
        links[0]->tell(9, 0, actors::Bytes(1));         // nor server
        CHECK(links[0]->stats().lost == before + 1);
        REQUIRE(in(10s, [&] { return got[2].heard() == told.size(); }));
        std::this_thread::sleep_for(20ms);
        const std::lock_guard guard(got[2].lock);
        CHECK(got[2].notes == told);
    }

    // One goes and comes back.
    for (int round = 0; round < 12; round++) {
        links[2]->stop();
        REQUIRE(in(10s, [&] { return !links[0]->connected(3); }));
        const uint64_t lost = links[0]->stats().lost;
        links[0]->send(0, m);
        CHECK(links[0]->stats().lost == lost + 1);
        if (round % 2) open(2);
        else must(links[2]->start(got[2].take(), got[2].hear()));
        REQUIRE(in(10s, all));
        const size_t had = got[2].size();
        links[0]->send(1, m);
        CHECK(in(5s, [&] { return got[2].size() == had + 1; }));
    }
    for (auto& l: links) l->stop();
    links[1]->send(0, m);                       // nobody hears it
    links[1]->stop();
}

// A server that takes nothing: what waits for it has a bound.
TEST_CASE("what waits for a server that is slow", "[links]")
{
    reactor_runs();
    BOTH_KINDS();
    const auto at = ports(2);
    std::atomic<bool> holds{};
    std::atomic<size_t> came{}, votes{};
    std::atomic<bool> stands{};
    auto s = settings(1, at);
    s.waiting = 1 << 20;
    const auto one = must(HrpcLinks::make(s));
    // Both have the same thread: while the second one takes nothing, the first one sends nothing.
    const auto two = must(HrpcLinks::make(settings(2, at)));
    must(one->start([](uint64_t, replication::Message) {}, [](uint64_t, uint64_t, actors::Bytes) {}));
    std::atomic<size_t> notes{};
    must(two->start([&](uint64_t, replication::Message m) {
        for (; holds; std::this_thread::sleep_for(1ms)) stands = true;
        came++;
        votes += m.kind == Kind::VOTE;
    }, [&](uint64_t, uint64_t, actors::Bytes) { notes++; }));
    REQUIRE(in(10s, [&] { return one->connected(2); }));
    holds = true;
    std::mt19937_64 dice(1);
    replication::Message m, vote;
    vote.kind = Kind::VOTE;
    vote.from = m.from = 1;
    vote.to = m.to = 2;
    m.kind = Kind::ENTRIES;
    m.count = 1;
    auto e = std::make_shared<Entries>();
    e->owned.assign(100'000, 7);
    e->list.push_back({});
    e->list[0].bytes = e->owned;
    m.data = e;
    one->send(0, m);
    REQUIRE(in(10s, [&] { return stands.load(); }));
    for (int i = 0; i < 99; i++) one->send(0, m);
    const uint64_t lost = one->stats().lost;
    CHECK(lost > 60);
    CHECK(lost < 100);
    for (int i = 0; i < 2000; i++) one->send(0, vote);
    CHECK(one->stats().lost == lost);           // entries are lost first
    one->tell(2, 0, actors::Bytes(100'000));
    CHECK(one->stats().lost == lost + 1);       // and notes
    for (int i = 0; i < 60'000; i++) one->send(0, vote);
    const uint64_t more = one->stats().lost - lost - 1;
    CHECK(more > 20'000);                       // but not all else is kept
    CHECK(more < 60'000);
    holds = false;
    CHECK(in(10s, [&] { return came == 62'100 - lost - more; }));
    CHECK(votes == 62'000 - more);
    CHECK(notes == 0);
    one->tell(2, 0, actors::Bytes(100'000));
    CHECK(in(10s, [&] { return notes == 1; }));
}

TEST_CASE("what waits is not for the next connection, and goes in parts", "[links]")
{
    reactor_runs();
    BOTH_KINDS();
    const auto at = ports(2);
    std::atomic<bool> holds{};
    std::atomic<size_t> came{};
    auto s = settings(1, at);
    s.waiting = 256 << 20;
    const auto one = must(HrpcLinks::make(s));
    auto other = settings(2, at);
    other.cpu = 1;
    const auto two = must(HrpcLinks::make(other));
    must(one->start([](uint64_t, replication::Message) {}, [](uint64_t, uint64_t, actors::Bytes) {}));
    must(two->start([&](uint64_t, replication::Message) {
        while (holds) std::this_thread::sleep_for(1ms);
        came++;
    }, [](uint64_t, uint64_t, actors::Bytes) {}));
    REQUIRE(in(10s, [&] { return one->connected(2); }));
    replication::Message m;
    m.from = 1;
    m.to = 2;
    m.kind = Kind::ENTRIES;
    m.count = 1;
    auto e = std::make_shared<Entries>();
    e->owned.assign(100'000, 7);
    e->list.push_back({});
    e->list[0].bytes = e->owned;
    m.data = e;
    constexpr uint64_t MANY = 600;              // 60 MB, and a connection has 16 under way
    const auto before = one->stats();
    for (uint64_t i = 0; i < MANY; i++) one->send(0, m);
    CHECK(in(20s, [&] { return came == MANY; }));
    const auto after = one->stats();
    CHECK(after.batches - before.batches >= 57);        // a batch is no more than 1 MiB
    CHECK(after.bytes - before.bytes > MANY * 100'000);

    holds = true;
    for (uint64_t i = 0; i < MANY; i++) one->send(0, m);
    std::this_thread::sleep_for(200ms);
    const auto began = std::chrono::steady_clock::now();
    CHECK(one->stats().connections == 2);
    auto servers = s.servers;
    servers.erase(2);
    must(one->set_servers(servers));            // it does not wait for a server that stands still, and the connection to it is over
    CHECK(in(3s, [&] { return one->stats().connections <= 1; }));      // that from it ends as well, and it comes again to be refused
    CHECK_FALSE(in(300ms, [&] { return one->stats().connections > 1; }));      // and there is no other one
    must(one->set_servers(s.servers));
    one->stop();                                // it does not wait either
    CHECK(std::chrono::steady_clock::now() - began < 3s);
    CHECK(one->stats().connections == 0);
    must(one->start([](uint64_t, replication::Message) {}, [](uint64_t, uint64_t, actors::Bytes) {}));
    holds = false;
    CHECK(in(10s, [&] { return one->connected(2); }));
    CHECK(one->stats().lost > MANY / 4);
    const size_t had = came;
    m.kind = Kind::VOTE;
    m.count = 0;
    m.data = nullptr;
    one->send(0, m);
    CHECK(in(10s, [&] { return came > had; }));
    std::this_thread::sleep_for(300ms);
    CHECK(came < MANY + MANY * 3 / 4);
}

// It would never get there otherwise, however often it is sent again.
TEST_CASE("an entry larger than all that may wait", "[links]")
{
    reactor_runs();
    BOTH_KINDS();
    const auto at = ports(2);
    std::atomic<size_t> came{};
    auto s = settings(1, at);
    s.waiting = 1 << 20;
    const auto one = must(HrpcLinks::make(s));
    const auto two = must(HrpcLinks::make(settings(2, at)));
    must(one->start([](uint64_t, replication::Message) {}, [](uint64_t, uint64_t, actors::Bytes) {}));
    must(two->start([&](uint64_t, replication::Message m) { came += static_cast<const Entries*>(m.data.get())->list[0].bytes.size(); }, [](uint64_t, uint64_t, actors::Bytes) {}));
    REQUIRE(in(10s, [&] { return one->connected(2); }));
    replication::Message m;
    m.from = 1;
    m.to = 2;
    m.kind = Kind::ENTRIES;
    m.count = 1;
    auto e = std::make_shared<Entries>();
    e->owned.assign(5 << 20, 7);
    e->list.push_back({});
    e->list[0].bytes = e->owned;
    m.data = e;
    one->send(0, m);
    CHECK(in(10s, [&] { return came == 5 << 20; }));
    CHECK(one->stats().lost == 0);
    one->stop();
    two->stop();
}

// TSan's memory of what was touched makes these many times slower.
#ifdef __SANITIZE_THREAD__
constexpr size_t LARGE = 40 << 20, MANY_OF = 1 << 20, ONE_OF = 20 << 20;
#else
constexpr size_t LARGE = 300 << 20, MANY_OF = 8 << 20, ONE_OF = 60 << 20;
#endif

// HRPC takes 256 MiB. What is said meanwhile does not wait for it, and what the shard says after it does.
TEST_CASE("an entry larger than a message of HRPC", "[links]")
{
    reactor_runs();
    BOTH_KINDS();
    const auto at = ports(2);
    const auto one = must(HrpcLinks::make(settings(1, at)));
    const auto two = must(HrpcLinks::make(settings(2, at)));
    std::atomic<size_t> came{}, votes{}, wrong{}, notes{}, early{};
    must(one->start([](uint64_t, replication::Message) {}, [](uint64_t, uint64_t, actors::Bytes) {}));
    must(two->start([&](uint64_t shard, replication::Message m) {
        if (m.kind == Kind::VOTE) {
            votes++;
            early += came == 0;
            return;
        }
        const auto bytes = static_cast<const Entries*>(m.data.get())->list[0].bytes;
        // Those of a shard come in their order.
        wrong += shard == 0 && m.index != came;
        for (size_t i = 0; i < bytes.size(); i += 4093) wrong += bytes[i] != uint8_t(i / 4093);
        if (shard == 0) came++;
        else early += came == 0;
    }, [&](uint64_t, uint64_t, actors::Bytes n) { notes += n.size(); }));
    REQUIRE(in(10s, [&] { return one->connected(2); }));
    const auto entry = [&](uint64_t index, size_t size) {
        replication::Message m;
        m.from = 1;
        m.to = 2;
        m.kind = Kind::ENTRIES;
        m.index = index;
        m.count = 1;
        auto e = std::make_shared<Entries>();
        e->owned.resize(size);
        for (size_t i = 0; i < size; i += 4093) e->owned[i] = uint8_t(i / 4093);
        e->list.push_back({});
        e->list[0].bytes = e->owned;
        m.data = e;
        return m;
    };
    const auto first = entry(0, LARGE);
    one->send(0, first);
    one->send(0, first);                                // once more, while it is on its way
    CHECK(one->stats().lost == 1);
    one->send(0, entry(1, 1000));
    one->send(1, entry(0, 1000));
    replication::Message vote;
    vote.from = 1;
    vote.to = 2;
    vote.kind = Kind::VOTE;
    one->send(0, vote);
    CHECK(in(20s, [&] { return came == 2; }));
    CHECK(votes == 1);
    CHECK(early == 2);
    CHECK(wrong == 0);
    one->tell(2, 0, actors::Bytes(LARGE));
    CHECK(in(20s, [&] { return notes == LARGE; }));
    one->send(0, entry(2, 1000));
    CHECK(in(10s, [&] { return came == 3; }));
    CHECK(wrong == 0);
    CHECK(one->stats().lost == 1);
    CHECK(one->stats().why == "");
    // The connection ends in the middle: the parts that came are not the beginning of the next one.
    const uint64_t went = one->stats().bytes;
    one->send(0, entry(3, LARGE));
    REQUIRE(in(10s, [&] { return one->stats().bytes > went + (20 << 20); }));
    auto servers = settings(1, at).servers, alone = servers;
    alone.erase(2);
    must(one->set_servers(alone));
    must(one->set_servers(servers));
    REQUIRE(in(10s, [&] { return one->connected(2); }));
    CHECK(came == 3);
    CHECK(one->stats().lost == 2);
    one->send(0, entry(3, LARGE - 5));
    CHECK(in(20s, [&] { return came == 4; }));
    CHECK(wrong == 0);
    one->stop();
    two->stop();
}

// Other addresses while the connections are there (docs/shard-copies-design.md, SC-e2).
TEST_CASE("addresses that change", "[links]")
{
    std::array<std::atomic<uint64_t>, 3> told{};
    reactor_runs();
    BOTH_KINDS();
    const auto at = ports(4);
    std::array<Got, 3> got;
    std::array<std::shared_ptr<HrpcLinks>, 3> links;
    const auto servers = [&](std::initializer_list<uint64_t> ids) {
        std::map<uint64_t, HrpcLinks::Address> all;
        for (const uint64_t id: ids) all[id] = at_port(id, at[id - 1]);
        return all;
    };
    const auto open = [&](size_t i, std::map<uint64_t, HrpcLinks::Address> all, bool starts = true) {
        auto s = settings(i + 1, at);
        s.servers = std::move(all);
        s.removed = [&, i](uint64_t by) { told[i] = by; };
        links[i] = must(HrpcLinks::make(s));
        if (starts) must(links[i]->start(got[i].take(), got[i].hear()));
    };
    const auto connected = [&](size_t a, size_t b) { return links[a]->connected(b + 1) && links[b]->connected(a + 1); };
    const auto send = [&](size_t from, size_t to) {
        replication::Message m;
        m.from = from + 1;
        m.to = to + 1;
        links[from]->send(0, std::move(m));
    };
    const auto comes = [&](size_t from, size_t to) {
        const size_t had = got[to].size();
        send(from, to);
        return in(5s, [&] { return got[to].size() > had; });
    };
    open(0, servers({1}));
    open(1, servers({1, 2}), false);
    CHECK_FALSE(links[0]->connected(2));
    must(links[0]->set_servers(servers({1, 2})));
    must(links[1]->start(got[1].take(), got[1].hear()));
    REQUIRE(in(10s, [&] { return connected(0, 1); }));

    // Another one is refused till it is one of them, and what goes between the others is not held up by it.
    open(2, servers({1, 2, 3}));
    REQUIRE(in(10s, [&] { return links[2]->stats().refused > 1; }));
    CHECK_THAT(links[2]->stats().why, ContainsSubstring("the server 3 is not one of the group"));
    const size_t had = got[1].size(), lost = links[0]->stats().lost;
    std::thread sends([&] {
        for (int i = 0; i < 2000; i++) {
            send(0, 1);
            if (i % 10 == 0) std::this_thread::sleep_for(100us);
        }
    });
    for (const size_t i: {0, 1}) must(links[i]->set_servers(servers({1, 2, 3})));
    sends.join();
    CHECK(in(10s, [&] { return got[1].size() == had + 2000; }));
    CHECK(links[0]->stats().lost == lost);
    REQUIRE(in(10s, [&] { return connected(0, 2) && connected(1, 2) && connected(0, 1); }));
    CHECK(comes(0, 2));
    CHECK(comes(2, 1));

    // One goes, and it is not known here that it was one. The others hear nothing more of it, and it is told.
    must(links[0]->set_servers(servers({1, 3})));
    CHECK_FALSE(links[0]->connected(2));
    const size_t others = links[0]->stats().lost, mine = got[0].size(), refused = links[1]->stats().refused;
    send(0, 1);
    CHECK(links[0]->stats().lost == others + 1);
    if (links[1]->connected(1)) send(1, 0);
    CHECK(in(10s, [&] { return links[1]->stats().refused > refused; }));
    CHECK_THAT(links[1]->stats().why, ContainsSubstring("the server 2 is not one of the group"));
    CHECK(in(5s, [&] { return !links[1]->connected(1); }));
    CHECK(got[0].size() == mine);
    CHECK(comes(1, 2));
    CHECK(comes(0, 2));

    // Its number is one that was given: it was removed, and hears of it without a word of its own.
    CHECK(told[1] == 0);
    must(links[0]->set_servers(servers({1, 2, 3}), 3));
    REQUIRE(in(10s, [&] { return connected(0, 1); }));
    must(links[0]->set_servers(servers({1, 3}), 3));
    CHECK(in(10s, [&] { return told[1] == 1; }));
    CHECK_THAT(links[1]->stats().why, ContainsSubstring("the server 2 was removed from the group"));
    CHECK(told[0] + told[2] == 0);
    CHECK(comes(0, 2));

    // One is elsewhere, and says so itself: the others find it before they have its new address, and as long as it is there.
    links[2]->stop();
    CHECK(in(5s, [&] { return !links[0]->connected(3) && !links[1]->connected(3); }));
    auto moved = servers({1, 2, 3});
    moved[3].port = at[3];
    open(2, moved);
    CHECK(in(10s, [&] { return connected(0, 2) && connected(1, 2); }));
    CHECK(comes(0, 2));
    CHECK(comes(2, 1));
    links[2]->stop();
    CHECK(in(5s, [&] { return !links[0]->connected(3) && !links[1]->connected(3); }));
    CHECK_FALSE(in(200ms, [&] { return links[0]->connected(3); }));
    open(2, moved);
    for (const size_t i: {0, 1}) must(links[i]->set_servers_soon(moved));       // from a thread that is not to wait
    CHECK(in(10s, [&] { return connected(0, 1) && connected(0, 2) && connected(1, 2); }));
    CHECK(comes(0, 2));
    CHECK(comes(1, 0));

    // It is to be elsewhere, and hears so where it is still: the connections that are there stay, and the next ones go to the new address.
    moved = servers({1, 2, 3});
    const size_t gone = links[0]->stats().lost;
    for (const size_t i: {0, 1}) must(links[i]->set_servers(moved));
    CHECK(comes(0, 2));
    CHECK(comes(2, 0));
    CHECK(comes(1, 2));
    CHECK(links[0]->stats().lost == gone);
    links[2]->stop();
    CHECK(in(5s, [&] { return !links[0]->connected(3) && !links[1]->connected(3); }));
    open(2, moved);
    CHECK(in(10s, [&] { return connected(0, 1) && connected(0, 2) && connected(1, 2); }));
    CHECK(comes(0, 2));

    // What can't be.
    const auto bad = [&](auto&& other) {
        auto all = moved;
        other(all);
        const auto st = links[0]->set_servers(all);
        return st ? std::string("no error") : std::string(st.error().message());
    };
    CHECK_THAT(bad([](auto& a) { a.erase(1); }), ContainsSubstring("the server 1 is to be among the addresses, with its own one"));
    CHECK_THAT(bad([](auto& a) { a[1].port++; }), ContainsSubstring("the server 1 is to be among the addresses, with its own one"));
    CHECK_THAT(bad([](auto& a) { a[2].host = "a..b"; }), ContainsSubstring("the server 2: \"a..b\" is no IPv4 address and no name of a host"));
    CHECK_FALSE(links[0]->set_servers_soon(servers({2, 3})));
    CHECK(links[0]->connected(2));
    CHECK(comes(0, 1));
    for (const auto& l: links) l->stop();
    // Stopped, it takes them all the same.
    must(links[0]->set_servers(servers({1, 2})));
    must(links[1]->set_servers_soon(servers({2})));
    must(links[1]->set_servers_soon(servers({1, 2})));         // one after the other, and also while it starts
    for (const size_t i: {0, 1}) must(links[i]->start(got[i].take(), got[i].hear()));
    CHECK(in(10s, [&] { return connected(0, 1); }));
    CHECK(comes(0, 1));
    for (const size_t i: {0, 1}) links[i]->stop();
}

TEST_CASE("names that a host can have", "[links]")
{
    for (const std::string good: {"127.0.0.1", "db1", "db1.lab", "DB-1.our_group.lab", "1a", "10.0.0.a1", "4.3.2.1.in-addr.arpa", "x0"}) {
        INFO(good);
        CHECK(HrpcLinks::is_host(good));
    }
    for (const std::string bad: {std::string(""), std::string("."), std::string("db1."), std::string(".lab"), std::string("a..b"), std::string("10.0.0.256"), std::string("10.1"),
                                 std::string("1"), std::string("10.0.0.0x10"), std::string("-a"), std::string("a-.b"), std::string("a b"), std::string("a/b"), std::string("*.lab"),
                                 std::string("db\0", 3), std::string(64, 'a'), std::string("::1")}) {
        INFO(bad);
        CHECK_FALSE(HrpcLinks::is_host(bad));
    }
    std::string longest;
    while (longest.size() < 250) longest += "abcdefghi.";
    CHECK(HrpcLinks::is_host(longest + "abc"));
    CHECK_FALSE(HrpcLinks::is_host(longest + "abcd"));
    CHECK_THAT(std::string(HrpcLinks::is_host("::1").error().message()), ContainsSubstring("IPv6 is not built"));
}

namespace {

// A server of names.
struct Names {
    std::mutex lock;
    std::condition_variable changed;
    std::map<std::string, std::vector<std::string>> all;
    std::map<std::string, size_t> asked;
    bool silent{};                              // it does not answer
    size_t waits{};                             // who waits for it then
    void set(const std::string& name, std::vector<std::string> at)
    {
        const std::lock_guard guard(lock);
        all[name] = std::move(at);
    }
    void answers(bool yes)
    {
        const std::lock_guard guard(lock);
        silent = !yes;
        changed.notify_all();
    }
    size_t times(const std::string& name)
    {
        const std::lock_guard guard(lock);
        return asked[name];
    }
    size_t waiting()
    {
        const std::lock_guard guard(lock);
        return waits;
    }
    Expected<std::vector<reactor::IPAddress>> lookup(const std::string& name)
    {
        std::unique_lock guard(lock);
        asked[name]++;
        waits++;
        changed.wait(guard, [&] { return !silent; });
        waits--;
        const auto it = all.find(name);
        if (it == all.end()) return make_error(ErrorCode::IO, "the name \"{}\" is not known: nobody has heard of it", name);
        std::vector<reactor::IPAddress> r;
        for (const auto& a: it->second) r.push_back(*reactor::parse_ipv4(U8StringView(a)));
        // Each answer begins with another one, and who took them by their places would get the same one again and again.
        if (!r.empty()) std::ranges::rotate(r, r.end() - ptrdiff_t(asked[name] % r.size()));
        return r;
    }
};

}

// The address of a server changes, its name is not known for a while, has several addresses, or is another one's; and the server of names is gone.
TEST_CASE("names of hosts", "[links][certificates]")
{
    reactor_runs();
    BOTH_KINDS();
    const auto port = ports(3);
    Names names;
    std::array<Got, 3> got;
    std::array<std::shared_ptr<HrpcLinks>, 3> links;
    const auto open = [&](size_t i, const std::string& listen) {
        auto s = settings(i + 1, port);
        for (auto& [id, a]: s.servers) a = {std::format("node-{}", id), a.port};
        s.listen = listen;
        s.lookup = [&names](const std::string& name) { return names.lookup(name); };
        links[i] = must(HrpcLinks::make(s));
        must(links[i]->start(got[i].take(), got[i].hear()));
    };
    const auto stop = [&](size_t i) { links[i]->stop(); };
    const auto both = [&](size_t a, size_t b) { return links[a]->connected(b + 1) && links[b]->connected(a + 1); };
    const auto comes = [&](size_t from, size_t to) {
        const size_t had = got[to].size();
        return in(10s, [&] {                    // what goes just when a connection ends is lost
            replication::Message m;
            m.from = from + 1;
            m.to = to + 1;
            links[from]->send(0, std::move(m));
            std::this_thread::sleep_for(5ms);
            return got[to].size() > had;
        });
    };
    names.set("node-1", {"127.0.0.1"});
    names.set("node-3", {"127.0.0.3"});

    // Nobody knows the second one. Without a certificate it has to be said that all addresses are meant.
    open(0, certified ? "" : "0.0.0.0");
    open(1, "127.0.0.2");
    REQUIRE(in(10s, [&] { return links[1]->connected(1) && names.times("node-2") > 2; }));
    CHECK_FALSE(links[0]->connected(2));
    CHECK_THAT(links[0]->stats().why, ContainsSubstring("nobody has heard of it"));
    CHECK(links[0]->stats().refused == 0);
    names.set("node-2", {"127.0.0.2"});
    REQUIRE(in(10s, [&] { return both(0, 1); }));
    CHECK(comes(0, 1));
    CHECK(comes(1, 0));

    // A connection that is there does not ask, and is not touched by what the name says now.
    const size_t asked = names.times("node-2");
    names.set("node-2", {"127.0.0.22"});
    std::this_thread::sleep_for(300ms);
    CHECK(names.times("node-2") == asked);
    CHECK(comes(0, 1));
    // It is there now.
    stop(1);
    open(1, "127.0.0.22");
    REQUIRE(in(10s, [&] { return both(0, 1); }));
    CHECK(comes(0, 1));
    CHECK(names.times("node-2") > asked);

    // Several addresses: nobody is at the first ones, or another server.
    stop(1);
    names.set("node-2", {"127.0.0.9", "127.0.0.3", "127.0.0.30", "127.0.0.8"});
    open(2, "127.0.0.3");
    open(1, "127.0.0.30");
    REQUIRE(in(20s, [&] { return both(0, 1) && both(0, 2) && both(1, 2); }));
    CHECK(comes(0, 1));

    // Nobody knows names any more. All are where they were.
    for (const bool silent: {false, true}) {
        CAPTURE(silent);
        if (silent) {
            names.answers(false);
        }
        else {
            const std::lock_guard guard(names.lock);
            names.all.clear();
        }
        stop(1);
        {
            // This one is new and knows nobody, but is found.
            open(1, "127.0.0.30");
            REQUIRE(in(10s, [&] { return links[0]->connected(2) && links[2]->connected(2); }));
            CHECK(comes(0, 1));
            CHECK_THAT(links[0]->stats().why, ContainsSubstring("It is looked for where it was, at 127.0.0.30"));
            CHECK_THAT(links[0]->stats().why, silent ? ContainsSubstring("nobody says yet where \"node-2\" is") : ContainsSubstring("nobody has heard of it"));
            CHECK_FALSE(links[1]->connected(1));
        }
        names.set("node-1", {"127.0.0.1"});
        names.set("node-2", {"127.0.0.30"});
        names.set("node-3", {"127.0.0.3"});
        if (silent) {
            // Nobody waits for it at an end.
            CHECK(names.waiting() > 0);
            const auto began = std::chrono::steady_clock::now();
            stop(1);
            CHECK(std::chrono::steady_clock::now() - began < 2s);
            links[1].reset();
            CHECK(names.waiting() > 0);
            names.answers(true);
            open(1, "127.0.0.30");
        }
        REQUIRE(in(10s, [&] { return both(0, 1) && both(1, 2); }));
    }

    // A name that leads to another server, which says so.
    stop(1);
    stop(2);
    {
        auto s = settings(1, port);
        for (auto& [id, a]: s.servers) a = {std::format("node-{}", id), id == 2 ? port[2] : a.port};
        s.listen = "127.0.0.1";
        s.lookup = [&names](const std::string& name) { return names.lookup(name); };
        stop(0);
        links[0] = must(HrpcLinks::make(s));
        names.set("node-2", {"127.0.0.3"});
        open(2, "127.0.0.3");
        must(links[0]->start(got[0].take(), got[0].hear()));
        REQUIRE(in(10s, [&] { return links[0]->stats().refused > 1; }));
        CHECK_THAT(links[0]->stats().why, ContainsSubstring(certified ? "hostname mismatch" : "the server 2 is called, and this is the server 3"));
        CHECK(in(10s, [&] { return links[0]->connected(3); }));
    }
    for (const size_t i: {0, 2}) stop(i);
}

// One that goes while a connection to it is being made, or between two tries.
TEST_CASE("a server that goes before it is connected", "[links]")
{
    reactor_runs();
    const auto at = ports(2);
    auto s = settings(1, at);
    s.pause = s.longest = 30s;
    auto alone = s.servers;
    alone.erase(2);
    const auto start = [](HrpcLinks& l) { must(l.start([](uint64_t, replication::Message) {}, [](uint64_t, uint64_t, actors::Bytes) {})); };
    {
        const auto one = must(HrpcLinks::make(s));
        start(*one);
        std::this_thread::sleep_for(100ms);     // nobody is there, and the next try is far away
        must(one->set_servers(alone));
        const auto began = std::chrono::steady_clock::now();
        one->stop();
        CHECK(std::chrono::steady_clock::now() - began < 3s);
    }
    // A program that accepts nobody, and has as many that wait as the system lets it. The next one is let in with its second or third try.
    const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(at[1]);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    const int on = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
    REQUIRE(::bind(fd, reinterpret_cast<const sockaddr*>(&a), sizeof(a)) == 0);
    REQUIRE(::listen(fd, 0) == 0);
    std::vector<int> others;
    for (int i = 0; i < 3; i++) {
        others.push_back(::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0));
        (void)::connect(others.back(), reinterpret_cast<const sockaddr*>(&a), sizeof(a));
    }
    const auto one = must(HrpcLinks::make(s));
    start(*one);
    std::this_thread::sleep_for(100ms);
    CHECK(one->stats().connections == 0);
    must(one->set_servers(alone));
    for (const int o: others) ::close(o);
    std::atomic<bool> ends{};
    std::atomic<size_t> let_in{};
    std::thread accepts([&] {
        while (!ends) {
            if (const int c = ::accept4(fd, nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK); c >= 0) {
                let_in++;
                others.push_back(c);
            }
        }
    });
    CHECK_FALSE(in(3500ms, [&] { return one->stats().connections > 0; }));
    ends = true;
    ::shutdown(fd, SHUT_RDWR);
    accepts.join();
    CHECK(let_in > 0);
    for (const int o: others) ::close(o);
    ::close(fd);
    one->stop();
}

// Plain links ask the other machine whether it is there: nothing else would say that it lost its power.
TEST_CASE("plain links have a time for the other machine", "[links]")
{
    certified = false;
    reactor_runs();
    const auto at = ports(2);
    Got got;
    auto s = settings(1, at);
    s.silence = 1234ms;
    const auto one = must(HrpcLinks::make(s));
    const auto two = must(HrpcLinks::make(settings(2, at)));
    must(one->start(got.take(), got.hear()));
    must(two->start(got.take(), got.hear()));
    REQUIRE(in(10s, [&] { return one->connected(2) && two->connected(1); }));
    // The sockets of this process: each of the two servers has one that it opened and one that it accepted.
    std::multiset<unsigned> limits;
    for (const auto& f: fs::directory_iterator("/proc/self/fd")) {
        const int fd = std::atoi(f.path().filename().c_str());
        sockaddr_in a{}, b{};
        socklen_t na = sizeof(a), nb = sizeof(b);
        if (::getsockname(fd, reinterpret_cast<sockaddr*>(&a), &na) || ::getpeername(fd, reinterpret_cast<sockaddr*>(&b), &nb) || a.sin_family != AF_INET) continue;
        if (std::ranges::none_of(at, [&](uint16_t p) { return p == ntohs(a.sin_port) || p == ntohs(b.sin_port); })) continue;
        unsigned limit = 0;
        int alive = 0;
        socklen_t n = sizeof(limit), m = sizeof(alive);
        if (::getsockopt(fd, IPPROTO_TCP, TCP_USER_TIMEOUT, &limit, &n) || ::getsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &alive, &m)) continue;
        limits.insert(alive ? limit : 0);
    }
    CHECK(limits == std::multiset<unsigned>{1234, 1234, 3000, 3000});
    one->stop();
    two->stop();
}

#ifdef MEMORIA_LINKS_QUIC

namespace {

// What is between a server and another one: it hands on each datagram, and does to it what the test says.
class Between {
    int listens_{-1};
    sockaddr_in to_{};
    std::atomic<bool> ends_{};
    std::thread thread_;
public:
    // `back`: it goes to who connected.
    std::function<void(std::vector<uint8_t>& datagram, bool back, const std::function<void(std::span<const uint8_t>)>& send)> does;     // set before, and not changed
    std::atomic<bool> holds{};                  // nothing goes through
    std::atomic<uint64_t> went{};

    Between(uint16_t at, uint16_t to, decltype(does) what = {}): does(std::move(what))
    {
        const auto address = [](uint16_t port) {
            sockaddr_in a{};
            a.sin_family = AF_INET;
            a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            a.sin_port = htons(port);
            return a;
        };
        to_ = address(to);
        const auto own = address(at);
        listens_ = ::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
        const int large = 4 << 20;
        ::setsockopt(listens_, SOL_SOCKET, SO_RCVBUF, &large, sizeof(large));
        REQUIRE(::bind(listens_, reinterpret_cast<const sockaddr*>(&own), sizeof(own)) == 0);
        thread_ = std::thread([this] { run(); });
    }
    ~Between()
    {
        ends_ = true;
        thread_.join();
        ::close(listens_);
    }

private:
    void run()
    {
        std::map<std::pair<uint32_t, uint16_t>, std::pair<int, sockaddr_in>> all;       // who connects: a socket for each
        std::vector<uint8_t> buffer(65536);
        const auto pass = [&](bool back, const std::function<void(std::span<const uint8_t>)>& send, ssize_t n) {
            if (holds) return;
            went++;
            std::vector<uint8_t> d(buffer.begin(), buffer.begin() + n);
            if (does) does(d, back, send);
            else send(d);
        };
        while (!ends_) {
            bool idle = true;
            sockaddr_in from{};
            socklen_t size = sizeof(from);
            for (ssize_t n; (n = ::recvfrom(listens_, buffer.data(), buffer.size(), 0, reinterpret_cast<sockaddr*>(&from), &size)) >= 0; size = sizeof(from)) {
                idle = false;
                auto [it, fresh] = all.try_emplace({from.sin_addr.s_addr, from.sin_port}, -1, from);
                if (fresh) {
                    it->second.first = ::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
                    (void)::connect(it->second.first, reinterpret_cast<const sockaddr*>(&to_), sizeof(to_));
                }
                pass(false, [fd = it->second.first](std::span<const uint8_t> d) { (void)!::send(fd, d.data(), d.size(), 0); }, n);
            }
            for (const auto& [who, at]: all) {
                const auto& [fd, a] = at;
                for (ssize_t n; (n = ::recv(fd, buffer.data(), buffer.size(), 0)) >= 0;) {
                    idle = false;
                    pass(true, [&](std::span<const uint8_t> d) { (void)!::sendto(listens_, d.data(), d.size(), 0, reinterpret_cast<const sockaddr*>(&a), sizeof(a)); }, n);
                }
            }
            if (idle) std::this_thread::sleep_for(200us);
        }
        for (const auto& [who, at]: all) ::close(at.first);
    }
};

replication::Message a_vote(uint64_t from, uint64_t to, uint64_t term = 1)
{
    replication::Message m;
    m.kind = Kind::VOTE;
    m.from = from;
    m.to = to;
    m.term = term;
    return m;
}

}

// GL1: whatever there is that is not the certificate of this server (docs/group-links-design.md).
TEST_CASE("who is let in, and who is not", "[links][certificates]")
{
    certified = true;
    reactor_runs();
    Keys& k = keys();
    tests::Authority strangers(k.dir, "strangers"), same(k.dir, "same");     // and below one that says that it is the group's
    fs::create_directories(k.dir / "false");
    tests::Authority liar(k.dir / "false", "group");
    // All at once, a pair of servers for each. One that calls before the other listens asks again after one second and after three.
    struct Pair {
        tests::Certificate has;                 // the second server
        std::string ends;                       // "in", "out"; "calls only", "is called only": it is let in one way
        std::string why{};                      // what it is told, or says itself
        std::string authority{}, name{"node-2"};    // that it believes, and that it has in the lists
        std::string other{};                    // what the first one is told or says
        std::shared_ptr<HrpcLinks> one{}, two{};
        std::unique_ptr<Got> got{std::make_unique<Got>()}, back{std::make_unique<Got>()};
    };
    std::vector<Pair> all;
    const auto add = [&](Pair p) { all.push_back(std::move(p)); };
    add({k.group->sign("right", {.names = "DNS:node-2"}), "in"});
    add({k.group->sign("one-of-many", {.names = "DNS:other.lab,IP:10.1.1.1,DNS:NODE-2"}), "in"});
    add({k.group->sign("says-no-uses", {.names = "DNS:node-2", .uses = ""}), "in"});
    add({strangers.sign("stranger", {.names = "DNS:node-2"}), "out", "unknown CA", "", "node-2", "verify: "});
    add({liar.sign("liar", {.names = "DNS:node-2"}), "out"});
    add({strangers.sign("stranger-2", {.names = "DNS:node-2"}), "out", "", strangers.file()});             // that believes nobody here
    add({k.group->sign("believes-others", {.names = "DNS:node-2"}), "out", "verify: ", strangers.file()});
    add({k.group->sign("ended", {.names = "DNS:node-2", .till = -60}), "out", "expired", "", "node-2", "verify: certificate has expired"});
    add({k.group->sign("not-yet", {.names = "DNS:node-2", .from = 3600}), "out", "", "", "node-2", "verify: certificate is not yet valid"});
    add({k.group->sign("server-only", {.names = "DNS:node-2", .uses = "serverAuth"}), "is called only"});
    add({k.group->sign("client-only", {.names = "DNS:node-2", .uses = "clientAuth"}), "calls only"});
    add({k.group->sign("another", {.names = "DNS:node-3"}), "out", "the server 2 is to have a certificate of \"node-2\", and this one is of DNS:node-3"});
    add({k.group->sign("first", {.names = "DNS:node-1"}), "out", "is of DNS:node-1"});
    add({k.group->sign("only-cn", {.names = "", .cn = "node-2"}), "out", "is of no name"});
    add({k.group->sign("longer", {.names = "DNS:node-2.lab,DNS:xnode-2,DNS:node-22,URI:node-2,email:a@node-2"}), "out", "node-22"});
    // A pattern is nobody, also one that TLS takes.
    add({k.group->sign("pattern", {.names = "DNS:*.a.lab"}), "out", "\"two.a.lab\", and this one is of DNS:*.a.lab", "", "two.a.lab"});
    add({k.group->sign("no-pattern", {.names = "DNS:two.a.lab"}), "in", "", "", "two.a.lab"});
    // An address as the name, which is the host if nothing else is said.
    add({k.group->sign("address", {.names = "IP:127.0.0.1"}), "in", "", "", ""});
    add({k.group->sign("address-as-dns", {.names = "DNS:127.0.0.1"}), "out", "is of DNS:127.0.0.1", "", ""});
    add({k.group->sign("other-address", {.names = "IP:127.0.0.2"}), "out", "is of IP Address:127.0.0.2", "", ""});
    for (Pair& p: all) {
        const auto at = ports(2);
        auto s = settings(1, at), t = settings(2, at);
        s.servers[2].name = t.servers[2].name = p.name;
        t.certificate = p.has.chain;
        t.key = p.has.key;
        t.checks = false;
        if (!p.authority.empty()) t.authority = p.authority;
        p.one = must(HrpcLinks::make(s));
        p.two = must(HrpcLinks::make(t));
        must(p.one->start(p.got->take(), p.got->hear()));
        must(p.two->start(p.back->take(), p.back->hear()));
    }
    // By what came: a connection that is about to be refused is there for a moment.
    const auto ends = [](const Pair& p) { return p.got->size() ? p.back->size() ? "in" : "calls only" : p.back->size() ? "is called only" : "out"; };
    const auto began = std::chrono::steady_clock::now();
    const auto as_it_should = [&] { return std::ranges::all_of(all, [&](const Pair& p) { return ends(p) == p.ends; }); };
    // Who is not let in has tried after 3 s.
    for (auto took = 0ns; took < 3500ms || (took < 10s && !as_it_should()); took = std::chrono::steady_clock::now() - began) {
        for (Pair& p: all) {                    // each says what it has to say as if it were let in
            p.two->send(0, a_vote(2, 1));
            p.two->tell(1, 0, actors::Bytes(3));
            p.one->send(0, a_vote(1, 2));
        }
        std::this_thread::sleep_for(2ms);
    }
    for (Pair& p: all) {
        CAPTURE(p.has.chain, p.two->stats().why, p.one->stats().why);
        CHECK(ends(p) == p.ends);
        CHECK((p.got->heard() > 0) == (p.ends == "in" || p.ends == "calls only"));
        CHECK((p.one->stats().refused + p.two->stats().refused > 0) == (p.ends != "in"));
        if (!p.why.empty()) CHECK_THAT(p.two->stats().why, ContainsSubstring(p.why));
        if (!p.other.empty()) CHECK_THAT(p.one->stats().why, ContainsSubstring(p.other));
    }
    for (Pair& p: all) {
        p.two->stop();
        p.one->stop();
    }

    // Two authorities in one file, as when the group gets a new one.
    {
        const auto file = (k.dir / "both.crt").string();
        std::ofstream out(file);
        for (const std::string& f: {k.group->file(), same.file()}) out << std::ifstream(f).rdbuf();
    }
    const auto at = ports(2);
    Got got;
    auto s = settings(1, at);
    s.authority = k.file("both.crt");
    const auto again = must(HrpcLinks::make(s));
    must(again->start(got.take(), got.hear()));
    auto t = settings(2, at);
    t.authority = k.file("both.crt");
    const auto c = same.sign("of-the-new-one", {.names = "DNS:node-2"});
    t.certificate = c.chain;
    t.key = c.key;
    const auto two = must(HrpcLinks::make(t));
    must(two->start(got.take(), got.hear()));
    CHECK(in(10s, [&] { return again->connected(2) && two->connected(1); }));
    two->stop();
    again->stop();
}

TEST_CASE("files and names that can't be", "[links][certificates]")
{
    certified = true;
    reactor_runs();
    const auto at = ports(2);
    const auto bad = [&](auto&& other) {
        auto s = settings(1, at);
        other(s);
        const auto l = HrpcLinks::make(s);
        return l ? std::string("no error") : std::string(l.error().message());
    };
    CHECK(bad([](auto&) {}) == "no error");
    for (auto part: {&HrpcLinks::Settings::certificate, &HrpcLinks::Settings::key, &HrpcLinks::Settings::authority}) {
        CHECK_THAT(bad([&](auto& s) { s.*part = ""; }), ContainsSubstring("go together"));
        CHECK_THAT(bad([&](auto& s) { s.*part = "/nowhere/a.pem"; }), ContainsSubstring("/nowhere/a.pem"));
        CHECK(bad([&](auto& s) { s.*part = "/dev/null"; }) != "no error");
    }
    CHECK_THAT(bad([](auto& s) { s.plain = true; }), ContainsSubstring("not with Settings::plain"));
    CHECK(bad([](auto& s) { s.key = keys().file("node-2.key"); }) != "no error");
    CHECK_THAT(bad([](auto& s) { s.servers[2].name = "node-1"; }), ContainsSubstring("the servers 1 and 2 both have the name \"node-1\""));
    CHECK_THAT(bad([](auto& s) { s.servers[2].name = "Node-1"; }), ContainsSubstring("the servers 1 and 2 both have the name"));
    CHECK_THAT(bad([](auto& s) { s.servers[1].name = s.servers[2].name = ""; }), ContainsSubstring("both have the name \"127.0.0.1\""));
    CHECK_THAT(bad([](auto& s) { s.servers[2].name = "*.lab"; }), ContainsSubstring("a pattern would be any server"));
    const auto one = must(HrpcLinks::make(settings(1, at)));
    auto servers = settings(1, at).servers;
    servers[2].name = "node-1";
    const auto st = one->set_servers(servers);
    REQUIRE_FALSE(st);
    CHECK_THAT(std::string(st.error().message()), ContainsSubstring("both have the name"));
}

// The start says what the others would say later, and another time.
TEST_CASE("a certificate that the others would refuse", "[links][certificates]")
{
    certified = true;
    reactor_runs();
    Keys& k = keys();
    tests::Authority strangers(k.dir, "strangers-3");
    const auto at = ports(2);
    const auto said = [&](const tests::Certificate& c) {
        auto s = settings(1, at);
        s.certificate = c.chain;
        s.key = c.key;
        const auto l = HrpcLinks::make(s);
        return l ? std::string("no error") : std::string(l.error().message());
    };
    CHECK(said(k.group->sign("own", {.names = "DNS:node-1"})) == "no error");
    CHECK(said(k.group->sign("own", {.names = "DNS:other,DNS:NODE-1", .uses = ""})) == "no error");
    CHECK_THAT(said(k.group->sign("own", {.names = "DNS:node-1", .till = -60})), ContainsSubstring("certificate has expired"));
    CHECK_THAT(said(k.group->sign("own", {.names = "DNS:node-1", .from = 3600})), ContainsSubstring("certificate is not yet valid"));
    CHECK_THAT(said(k.group->sign("own", {.names = "DNS:node-1", .uses = "serverAuth"})), ContainsSubstring("extendedKeyUsage = serverAuth,clientAuth"));
    CHECK_THAT(said(k.group->sign("own", {.names = "DNS:node-1", .uses = "clientAuth"})), ContainsSubstring("extendedKeyUsage = serverAuth,clientAuth"));
    CHECK_THAT(said(strangers.sign("own-3", {.names = "DNS:node-1"})), ContainsSubstring("would refuse"));
    CHECK_THAT(said(k.group->sign("own", {.names = "DNS:node-2"})), ContainsSubstring("it is of DNS:node-2, and this server, 1, has the name \"node-1\""));
    CHECK_THAT(said(k.group->sign("own", {.names = "", .cn = "node-1"})), ContainsSubstring("it is of no name"));
    const auto c = k.group->sign("own", {.names = "DNS:node-1"});
    for (const auto mode: {fs::perms::group_read, fs::perms::others_read, fs::perms::group_write}) {
        fs::permissions(c.key, fs::perms::owner_read | fs::perms::owner_write | mode);
        CHECK_THAT(said(c), ContainsSubstring("others can read the key"));
    }
    fs::permissions(c.key, fs::perms::owner_read);
    CHECK(said(c) == "no error");
}

// GL4. New files while messages go: nothing is lost, and the connection is the one that it was. Wrong ones change nothing.
TEST_CASE("new certificates while it runs", "[links][certificates]")
{
    certified = true;
    reactor_runs();
    Keys& k = keys();
    tests::Authority next(k.dir, "next");
    const auto at = ports(2);
    std::vector<HrpcLinks::Settings> set{settings(1, at), settings(2, at)};
    std::vector<tests::Certificate> has;
    const auto authorities = [&](std::initializer_list<std::string> files) {
        std::string all;
        for (const std::string& f: files) {
            std::ifstream in(f);
            all.append(std::istreambuf_iterator<char>(in), {});
        }
        std::ofstream(k.dir / "believed.crt") << all;
    };
    authorities({k.group->file()});
    std::vector<std::shared_ptr<HrpcLinks>> links;
    Got got[2];
    for (int i = 0; i < 2; i++) {
        const auto c = k.group->sign(std::format("renewed-{}", i + 1), {.names = std::format("DNS:node-{}", i + 1)});
        set[i].certificate = c.chain;
        set[i].key = c.key;
        set[i].authority = (k.dir / "believed.crt").string();
        links.push_back(must(HrpcLinks::make(set[i])));
    }
    for (int i = 0; i < 2; i++) must(links[i]->start(got[i].take(), got[i].hear()));
    REQUIRE(in(10s, [&] { return links[0]->connected(2) && links[1]->connected(1); }));
    const auto until = [&](int i, uint64_t of) { return links[i]->certificates().at(of).until; };
    CHECK(links[0]->certificates().size() == 2);
    CHECK(until(0, 1) == until(1, 1));
    CHECK(until(0, 2) == until(1, 2));

    std::atomic<bool> ends{};
    std::atomic<uint64_t> sent{};
    std::thread writes([&] {
        while (!ends) {
            links[0]->send(0, a_vote(1, 2, ++sent));
            std::this_thread::sleep_for(500us);
        }
    });
    const auto one = [&](int i, tests::Authority& by, long days) {
        (void)by.sign(std::format("renewed-{}", i + 1), {.names = std::format("DNS:node-{}", i + 1), .till = days * 24 * 3600});
        if (&by == &next) {                     // the same place as before
            CHECK(fs::exists(set[i].certificate));
        }
    };
    // Each in its turn, under the messages.
    for (long days = 2; days < 12; days++) {
        for (int i = 0; i < 2; i++) {
            const auto had = until(i, i + 1);
            one(i, *k.group, days);
            CHECK(until(i, i + 1) == had);      // not yet
            must(links[i]->new_certificates());
            CHECK(until(i, i + 1) > had);
        }
    }
    // Another authority: first believed beside the old one, then it signs, then the old one goes.
    authorities({k.group->file(), next.file()});
    for (const auto& l: links) must(l->new_certificates());
    for (int i = 0; i < 2; i++) {
        one(i, next, 20);
        must(links[i]->new_certificates());
    }
    authorities({next.file()});
    for (const auto& l: links) must(l->new_certificates());
    // What is wrong changes nothing.
    const auto had = links[0]->certificates();
    const auto wrong = [&](const char* words) {
        const auto r = links[0]->new_certificates();
        CHECK_THAT(r ? std::string("no error") : std::string(r.error().message()), ContainsSubstring(words));       // a thread still writes: no REQUIRE
        CHECK(links[0]->certificates() == had);
    };
    one(0, *k.group, 20);
    wrong("would refuse");
    (void)next.sign("renewed-1", {.names = "DNS:node-1", .till = -5});
    wrong("expired");
    (void)next.sign("renewed-1", {.names = "DNS:node-7"});
    wrong("it is of DNS:node-7");
    fs::copy_file(set[1].key, set[0].key, fs::copy_options::overwrite_existing);
    wrong("renewed-1");                         // a key of another one
    fs::remove(set[0].key);
    wrong("renewed-1.key");
    ends = true;
    writes.join();
    CHECK(in(10s, [&] { return got[1].size() == sent; }));
    CHECK(links[0]->stats().lost == 0);
    CHECK(links[0]->stats().refused + links[1]->stats().refused == 0);
    {
        const std::lock_guard guard(got[1].lock);
        bool good = true;
        for (size_t i = 0; i < got[1].all.size(); i++) good &= got[1].all[i].second.term == i + 1;
        CHECK(good);
    }
    // A connection that is made now uses them: the old authority is believed by neither.
    links[1]->stop();
    CHECK(in(5s, [&] { return !links[0]->connected(2); }));
    links[1] = must(HrpcLinks::make(set[1]));
    must(links[1]->start(got[1].take(), got[1].hear()));
    CHECK(in(10s, [&] { return links[0]->connected(2) && links[1]->connected(1); }));
    CHECK(until(1, 1) == had.at(1).until);
    links[1]->stop();
    auto old = settings(2, at);
    const auto of_old = must(HrpcLinks::make(old));
    Got none;
    must(of_old->start(none.take(), none.hear()));
    CHECK(in(8s, [&] { return of_old->stats().refused > 0; }));
    CHECK_FALSE(of_old->connected(1));
    CHECK_FALSE(links[0]->connected(2));
    of_old->stop();
    links[0]->stop();
}

// A connection outlives its certificates. What the others show is looked up again when it ends soon, and not taken from the connection that is there.
TEST_CASE("a certificate that ends", "[links][certificates]")
{
    certified = true;
    reactor_runs();
    Keys& k = keys();
    const auto at = ports(2);
    auto s = settings(1, at), t = settings(2, at);
    const auto c = k.group->sign("short", {.names = "DNS:node-2", .till = 4});
    t.certificate = c.chain;
    t.key = c.key;
    Got got, back;
    const auto one = must(HrpcLinks::make(s));
    const auto two = must(HrpcLinks::make(t));
    must(one->start(back.take(), back.hear()));
    must(two->start(got.take(), got.hear()));
    REQUIRE(in(10s, [&] { return one->connected(2) && two->connected(1); }));
    const auto ends = one->certificates().at(2);
    CHECK(ends.ends_soon());
    CHECK_FALSE(one->certificates().at(1).ends_soon());
    std::this_thread::sleep_until(ends.until + 1500ms);
    for (const auto& [l, from, to, g]: {std::tuple(one, 1, 2, &got), std::tuple(two, 2, 1, &back)}) {
        CHECK(l->connected(to));
        l->send(0, a_vote(from, to));
        CHECK(in(5s, [&] { return g->size() == 1; }));
    }
    CHECK(one->certificates().at(2) == ends);
    CHECK_FALSE(two->new_certificates());       // the same file
    (void)k.group->sign("short", {.names = "DNS:node-2"});
    must(two->new_certificates());
    CHECK(in(15s, [&] { return one->certificates().at(2).until > ends.until; }));
    CHECK_FALSE(one->certificates().at(2).ends_soon());
    CHECK(one->stats().lost + two->stats().lost == 0);
    CHECK(one->stats().refused + two->stats().refused == 0);
    CHECK((got.size() == 1 && back.size() == 1));
    one->stop();
    two->stop();
}

// GL2: a key that was stolen is of no use when its server has another name.
TEST_CASE("a server that gets another name", "[links][certificates]")
{
    certified = true;
    reactor_runs();
    const auto at = ports(2);
    Got got, other;
    const auto one = must(HrpcLinks::make(settings(1, at)));
    const auto thief = must(HrpcLinks::make(settings(2, at)));
    must(one->start(got.take(), got.hear()));
    must(thief->start(other.take(), other.hear()));
    REQUIRE(in(10s, [&] { return one->connected(2) && thief->connected(1); }));
    thief->send(0, a_vote(2, 1));
    REQUIRE(in(5s, [&] { return got.size() == 1; }));
    auto servers = settings(1, at).servers;
    servers[2].name = "node-2b";
    must(one->set_servers(servers));
    CHECK_FALSE(one->connected(2));
    for (int i = 0; i < 50; i++) {              // over the connection that it has
        thief->send(0, a_vote(2, 1));
        one->send(0, a_vote(1, 2));
        std::this_thread::sleep_for(2ms);
    }
    CHECK(in(5s, [&] { return !thief->connected(1) && thief->stats().refused > 1; }));
    CHECK(got.size() == 1);
    CHECK(other.size() == 0);
    CHECK_THAT(thief->stats().why, ContainsSubstring("\"node-2b\", and this one is of DNS:node-2"));
    thief->stop();
    auto s = settings(2, at);
    s.servers = servers;
    const auto c = keys().group->sign("node-2b", {.names = "DNS:node-2b"});
    s.certificate = c.chain;
    s.key = c.key;
    const auto two = must(HrpcLinks::make(s));
    must(two->start(other.take(), other.hear()));
    CHECK(in(10s, [&] { return one->connected(2) && two->connected(1); }));
    two->stop();
    one->stop();
}

// GL1 once more: one that is between two servers reads nothing, and what it changes, doubles and sends again later does nothing.
TEST_CASE("one between two servers", "[links][certificates]")
{
    certified = true;
    reactor_runs();
    const auto at = ports(3);
    std::mutex lock;
    std::mt19937_64 dice(std::random_device{}()), others(dice());      // the messages', and that of the one between
    std::vector<std::vector<uint8_t>> kept;
    const std::string secret = "the row that nobody is to read";
    std::atomic<size_t> read{}, changed{};
    std::atomic<bool> bad{};
    const auto one_way = [&](std::vector<uint8_t>& d, bool, const std::function<void(std::span<const uint8_t>)>& send) {
        const std::lock_guard guard(lock);
        read += std::string_view(reinterpret_cast<const char*>(d.data()), d.size()).find(secret.substr(0, 12)) != std::string_view::npos;
        if (!bad) return send(d);
        switch (others() % 40) {
            case 0: {                           // changed, and not as it was after it
                for (int i = 1 + int(others() % 3); i; i--) d[others() % d.size()] ^= uint8_t(1 + others() % 255);
                changed++;
                return send(d);
            }
            case 1: send(d); return send(d);
            case 2: d.resize(1 + others() % d.size()); changed++; return send(d);
            case 3: {
                std::vector<uint8_t> any(1 + others() % 1400);
                for (uint8_t& b: any) b = uint8_t(others());
                send(any);
                return send(d);
            }
            case 4: {                           // one of before
                if (kept.size() < 200) kept.push_back(d);
                else kept[others() % kept.size()] = d;
                send(d);
                return send(kept[others() % kept.size()]);
            }
            default: return send(d);
        }
    };
    Between between(at[2], at[1], one_way);
    Got got, back;
    auto s = settings(1, at);
    s.servers.erase(3);
    s.servers[2].port = at[2];
    s.silence = 30s;                            // what is lost is sent again, and the connection stays
    const auto one = must(HrpcLinks::make(s));
    auto t = settings(2, at);
    t.servers.erase(3);
    t.silence = 30s;
    const auto two = must(HrpcLinks::make(t));
    must(one->start(back.take(), back.hear()));
    must(two->start(got.take(), got.hear()));
    REQUIRE(in(10s, [&] { return one->connected(2); }));
    bad = true;
    std::vector<std::string> sent;
    for (uint64_t n = 0; n < 4000; n++) {
        auto m = any(dice, 20'000);
        m.from = 1;
        m.to = 2;
        if (n % 3 == 0) {
            auto e = std::make_shared<Entries>();
            e->owned.assign(secret.begin(), secret.end());
            e->list.push_back({});
            e->list[0].bytes = e->owned;
            m.kind = Kind::ENTRIES;
            m.count = 1;
            m.data = e;
        }
        sent.push_back(text(m));
        one->send(0, std::move(m));
        if (n % 20 == 0) std::this_thread::sleep_for(1ms);
    }
    CHECK(in(30s, [&] { return got.size() >= sent.size(); }));
    std::this_thread::sleep_for(50ms);
    {
        const std::lock_guard guard(got.lock);
        std::vector<std::string> came;
        for (const auto& [shard, m]: got.all) came.push_back(text(m));
        CHECK(came == sent);
    }
    CHECK(one->stats().lost == 0);
    CHECK(one->stats().refused == 0);
    CHECK(changed > 10);
    CHECK(read == 0);
    one->stop();
    two->stop();
}

// GL3. Another server that went without a word and is there again says that it does not know the connection, and is believed.
TEST_CASE("a server that was killed and is there again", "[links][certificates]")
{
    certified = true;
    reactor_runs();
    const auto at = ports(4);
    Between between(at[2], at[1]);
    Got got, back;
    auto s = settings(1, at);
    s.servers.erase(3);
    s.servers.erase(4);
    s.servers[2].port = at[2];
    s.silence = 20s;
    const auto one = must(HrpcLinks::make(s));
    must(one->start(back.take(), back.hear()));
    auto t = settings(2, at);
    t.servers.erase(3);
    t.servers.erase(4);
    t.servers[1].port = at[3];                  // else it would say where it is, and be called there
    t.silence = 20s;
    auto two = must(HrpcLinks::make(t));
    must(two->start(got.take(), got.hear()));
    REQUIRE(in(10s, [&] { return one->connected(2); }));
    const auto killed = [&] {
        between.holds = true;                   // it says nothing
        two->stop();
        CHECK(one->connected(2));
        two = must(HrpcLinks::make(t));
        must(two->start(got.take(), got.hear()));
        between.holds = false;
    };
    // As the leader's messages, one each 20 ms.
    const auto hears = [&](std::chrono::milliseconds time) {
        const size_t had = got.size();
        const auto began = std::chrono::steady_clock::now();
        const bool good = in(time, [&] {
            one->send(0, a_vote(1, 2));
            std::this_thread::sleep_for(20ms);
            return got.size() > had;
        });
        UNSCOPED_INFO("after " << std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - began).count() << " ms");
        return good;
    };
    CHECK(hears(1s));
    for (int i = 0; i < 3; i++) {
        killed();
        CHECK(hears(5s));
    }
    // With another key it can't say so, and the silence has to tell.
    one->stop();
    s.silence = 1500ms;
    const auto again = must(HrpcLinks::make(s));
    must(again->start(back.take(), back.hear()));
    REQUIRE(in(10s, [&] { return again->connected(2); }));
    between.holds = true;
    two->stop();
    const auto c = keys().group->sign("node-2-new", {.names = "DNS:node-2"});
    t.certificate = c.chain;
    t.key = c.key;
    two = must(HrpcLinks::make(t));
    must(two->start(got.take(), got.hear()));
    between.holds = false;
    const size_t had = got.size();
    CHECK(in(8s, [&] {
        again->send(0, a_vote(1, 2));
        std::this_thread::sleep_for(20ms);
        return got.size() > had;
    }));
    two->stop();
    again->stop();
}

// GL3. The network goes, for longer than the silence, and comes back.
TEST_CASE("a network that goes and comes back", "[links][certificates]")
{
    certified = true;
    reactor_runs();
    const auto at = ports(4);
    Between between(at[2], at[1]);
    Got got, back;
    auto s = settings(1, at);
    s.servers.erase(3);
    s.servers.erase(4);
    s.servers[2].port = at[2];
    s.silence = 1000ms;
    s.longest = 2000ms;
    const auto one = must(HrpcLinks::make(s));
    auto t = settings(2, at);
    t.servers.erase(3);
    t.servers.erase(4);
    t.servers[1].port = at[3];                  // else it would say where it is, and be called there
    const auto two = must(HrpcLinks::make(t));
    must(one->start(back.take(), back.hear()));
    must(two->start(got.take(), got.hear()));
    REQUIRE(in(10s, [&] { return one->connected(2); }));
    std::this_thread::sleep_for(2500ms);        // nobody says anything for longer than the silence, and it stays
    CHECK(one->connected(2));
    CHECK(one->stats().batches == 0);
    between.holds = true;
    const auto began = std::chrono::steady_clock::now();
    CHECK(in(4s, [&] { return !one->connected(2); }));
    CHECK(std::chrono::steady_clock::now() - began > 300ms);
    std::this_thread::sleep_for(3500ms);
    between.holds = false;
    CHECK(in(5s, [&] { return one->connected(2); }));
    one->send(0, a_vote(1, 2));
    CHECK(in(5s, [&] { return got.size() == 1; }));
    // A stop does not wait for a server that is not there.
    between.holds = true;
    CHECK(in(4s, [&] { return !one->connected(2); }));
    std::this_thread::sleep_for(300ms);
    const auto stops = std::chrono::steady_clock::now();
    one->stop();
    CHECK(std::chrono::steady_clock::now() - stops < 1s);
    two->stop();
}

#endif

// ---- Servers that are processes

namespace {

// Counts what it gets for each sender, and sends it to the outside.
struct Echo final: Body {
    uint64_t n{};
    Expected<bool> open(circuit::Shelf& shelf) override
    {
        bool there = false;
        LOGOS_TRY_VOID(shelf.each(0, 1, [&](int64_t, std::span<const uint8_t> v) -> Expected<bool> {
            n = PackReader(v).number();
            return there = true;
        }));
        return there;
    }
    Expected<void> take(const Entry& e, std::vector<Message>& out) override
    {
        n++;
        PackWriter w;
        w.number(PackReader(e.bytes).number());
        w.number(n);
        out.push_back({OUTSIDE, std::move(w.out)});
        return {};
    }
    std::optional<int64_t> wake() const override { return std::nullopt; }
    size_t bytes() const override { return 100; }
    Expected<void> write(circuit::Shelf& shelf) override
    {
        PackWriter w;
        w.number(n);
        return shelf.put(0, w.out);
    }
    void done(bool) noexcept override {}
};

}

// A new server takes the place of the first one, while messages go in (SC-e2).
TEST_CASE("another server over connections", "[links][copies]")
{
    reactor_runs();
    BOTH_KINDS();
    const auto at = ports(4);
    const fs::path path = fs::temp_directory_path() / std::format("memoria-links-comes-{}", ::getpid());
    fs::remove_all(path);
    fs::create_directories(path);
    std::mutex lock;
    std::map<uint64_t, std::set<std::pair<uint64_t, uint64_t>>> out;
    std::array<std::shared_ptr<HrpcLinks>, 4> links;
    std::array<std::unique_ptr<Shards>, 4> all;
    const auto addresses = [&](std::initializer_list<uint64_t> ids) {
        std::map<uint64_t, HrpcLinks::Address> servers;
        for (const uint64_t id: ids) servers[id] = at_port(id, at[id - 1]);
        return servers;
    };
    const auto open = [&](size_t i, std::map<uint64_t, HrpcLinks::Address> servers) {
        auto s = settings(i + 1, at);
        s.servers = std::move(servers);
        links[i] = must(HrpcLinks::make(s));
        Shards::Settings of;
        of.shards = 4;
        of.threads = 2;
        of.pin = false;
        of.shard.cache_mb = 8;
        of.others = Shards::Others{.group = "a test", .self = i + 1, .servers = {1, 2, 3}, .joins = i == 3, .links = links[i], .tick = 20ms, .unknown = 5000ms};
        all[i] = must(Shards::open((path / std::to_string(i + 1)).string(), of, [](std::string_view, uint64_t) -> Expected<std::unique_ptr<Body>> { return std::make_unique<Echo>(); },
            [&](uint64_t shard, const Shard::Out& o) {
                const std::lock_guard guard(lock);
                out[PackReader(o.bytes).number()].emplace(shard, o.number);
                return true;
            }));
    };
    for (size_t i = 0; i < 3; i++) open(i, addresses({1, 2, 3}));
    std::vector<uint64_t> actors;
    REQUIRE(in(30s, [&] {
        const auto a = all[1]->make("echo@1");
        if (a) actors.push_back(*a);
        return actors.size() == 8;
    }));
    std::atomic<bool> stops{};
    std::atomic<uint64_t> done{};
    std::thread client([&] {
        for (uint64_t n = 1; !stops; n++) {
            PackWriter w;
            w.number(n);
            if (!all[1]->send(actors[n % 8], std::move(w.out))) break;      // nobody that it needs is lost
            done = n;
        }
    });
    CHECK(in(10s, [&] { return done > 100; }));
    open(3, addresses({1, 2, 3, 4}));
    for (const size_t i: {0, 1, 2}) must(links[i]->set_servers(addresses({1, 2, 3, 4})));
    must(all[2]->set_servers({2, 3, 4}));
    const auto has = [&](size_t i) { return std::ranges::all_of(all[i]->stats(), [](const auto& x) { return x.servers == std::vector<uint64_t>{2, 3, 4} && x.useless.empty(); }); };
    for (const size_t i: {1, 2, 3}) CHECK(in(10s, [&] { return has(i); }));
    all[0].reset();
    links[0]->stop();
    for (const size_t i: {1, 2, 3}) must(links[i]->set_servers(addresses({2, 3, 4})));
    const uint64_t before = done;
    CHECK(in(20s, [&] { return done > before + 100; }));
    stops = true;
    client.join();
    CHECK(in(10s, [&] { const std::lock_guard guard(lock); return out.size() == done; }));
    {
        const std::lock_guard guard(lock);
        for (const auto& [n, where]: out) CHECK(where.size() == 1);
    }
    for (auto& s: all) s.reset();
    for (const auto& l: links) l->stop();
    fs::remove_all(path);
}

namespace {

// How large the largest entry is.
struct Measured final: Links {
    std::shared_ptr<Links> links;
    std::atomic<size_t>* most{};
    Expected<void> start(Take take, Hear hear) override { return links->start(std::move(take), std::move(hear)); }
    void send(uint64_t shard, replication::Message m) override
    {
        if (m.kind == Kind::ENTRIES && m.data) {
            for (const auto& e: static_cast<const Entries*>(m.data.get())->list) {
                for (size_t was = *most; was < e.bytes.size() && !most->compare_exchange_weak(was, e.bytes.size());) {}
            }
        }
        links->send(shard, std::move(m));
    }
    void tell(uint64_t to, uint64_t shard, std::vector<uint8_t> note) override { links->tell(to, shard, std::move(note)); }
    void stop() noexcept override { links->stop(); }
};

}

// Many calls that wait are not one turn if they are large: it is one entry of the log, and a server that writes it and sends it says nothing meanwhile
// (docs/shard-copies-design.md, 4).
TEST_CASE("large calls to a shard with copies", "[links][copies]")
{
    reactor_runs();
    BOTH_KINDS();
    const auto at = ports(3);
    const fs::path path = fs::temp_directory_path() / std::format("memoria-links-large-{}", ::getpid());
    fs::remove_all(path);
    fs::create_directories(path);
    std::mutex lock;
    std::map<uint64_t, std::set<std::pair<uint64_t, uint64_t>>> out;     // the same may come twice
    std::array<std::shared_ptr<HrpcLinks>, 3> links;
    std::array<std::unique_ptr<Shards>, 3> all;
    std::atomic<size_t> most{};
    for (size_t i = 0; i < 3; i++) {
        links[i] = must(HrpcLinks::make(settings(i + 1, at)));
        Shards::Settings of;
        of.shards = 4;
        of.threads = 2;
        of.pin = false;
        of.shard.cache_mb = 8;
        // Servers that wait for their leader for 300 to 600 ms: less than an entry of 300 MiB takes.
        auto measured = std::make_shared<Measured>();
        measured->links = links[i];
        measured->most = &most;
        of.others = Shards::Others{.group = "a test", .self = i + 1, .servers = {1, 2, 3}, .links = measured, .tick = 30ms, .unknown = 60'000ms};
        all[i] = must(Shards::open((path / std::to_string(i + 1)).string(), of, [](std::string_view, uint64_t) -> Expected<std::unique_ptr<Body>> { return std::make_unique<Echo>(); },
            [&](uint64_t shard, const Shard::Out& o) {
                const std::lock_guard guard(lock);
                out[PackReader(o.bytes).number()].emplace(shard, o.number);
                return true;
            }));
    }
    std::vector<uint64_t> actors;
    REQUIRE(in(30s, [&] {
        const auto a = all[0]->make("echo@1");
        if (a) actors.push_back(*a);
        return actors.size() == 4;
    }));
    uint64_t n = 0;
    const auto send = [&](const std::string& what, size_t server, size_t calls, size_t size) {
        INFO(what);
        const uint64_t actor = actors[0];
        struct Went {
            std::mutex lock;
            size_t good{}, bad{};
            std::string why;
        };
        const auto went = std::make_shared<Went>();     // a call may end after this gave it up
        const uint64_t first = n + 1;
        for (size_t c = 0; c < calls; c++) {
            PackWriter w;
            w.number(++n);
            w.out.resize(size, 5);
            all[server]->send(actor, std::move(w.out), [went](Expected<void> st) {
                const std::lock_guard guard(went->lock);
                if (!st) went->why = st.error().message();
                (st ? went->good : went->bad)++;
            });
        }
        CHECK(in(60s, [&] { const std::lock_guard guard(went->lock); return went->good + went->bad == calls; }));
        {
            const std::lock_guard guard(went->lock);
            CAPTURE(went->why);
            CHECK(went->good == calls);
        }
        CHECK(in(20s, [&] {
            const std::lock_guard guard(lock);
            for (uint64_t k = first; k <= n; k++) if (out[k].size() != 1) return false;
            return true;
        }));
    };
    for (const size_t server: {0, 1, 2}) send(std::format("many calls at {}", server + 1), server, 40, MANY_OF);
    CHECK(most < (17 << 20));           // what a turn has, 8 MiB, and the call that made it full
    for (const size_t server: {0, 1, 2}) {
        send(std::format("one call at {}", server + 1), server, 1, ONE_OF);
        CHECK(most > ONE_OF);
        send(std::format("a small one at {}", server + 1), server, 1, 10);
        const auto refused = all[server]->send(actors[0], actors::Bytes((64 << 20) + 1));
        REQUIRE_FALSE(refused);
        CHECK(error_code(refused.error()) == ErrorCode::INVALID_ARGUMENT);
        CHECK(std::string(refused.error().message()).find("no more than 67108864") != std::string::npos);
        size_t no = 0;                  // told at once, here
        const auto is_no = [&](Expected<void> st) { no += !st && error_code(st.error()) == ErrorCode::INVALID_ARGUMENT; };
        all[server]->make("echo@1", actors[0], actors::Bytes((64 << 20) + 1), is_no);
        std::vector<Shards::Given> two;
        for (const size_t i: {0, 1}) two.push_back({actors[i], actors::Bytes(33 << 20), ""});
        all[server]->give(std::move(two), is_no);
        CHECK(no == 2);
    }
    for (auto& s: all) s.reset();
    for (const auto& l: links) l->stop();
    fs::remove_all(path);
}

namespace {

// What a server and the test say to each other, a line each: to it "make SHARD ID", "send ACTOR ATTEMPT", "stop"; from it "ready", "made ID ACTOR",
// "done ATTEMPT", "refused ATTEMPT", "unknown ATTEMPT", "out SHARD NUMBER ATTEMPT N", "leads SHARD LEADER", "stopped".
int serve(uint64_t self, const std::string& dir, const std::vector<uint16_t>& at, int from, int to)
{
    certified = std::getenv("MEMORIA_LINKS_KEYS");
    reactor_runs();
    std::mutex lock;
    const auto say = [&](std::string line) {
        line += '\n';
        const std::lock_guard guard(lock);
        for (std::string_view left = line; !left.empty();) {
            const ssize_t n = ::write(to, left.data(), left.size());
            if (n <= 0) return;
            left.remove_prefix(size_t(n));
        }
    };
    auto links = HrpcLinks::make(settings(self, at));      // with a build that is named: this program is a gigabyte, and its digest takes a second
    if (!links) return 2;
    Shards::Settings of;
    of.shards = 4;
    of.threads = 2;
    of.pin = false;
    of.shard.cache_mb = 8;
    of.shard.point_bytes = 50'000;
    of.others = Shards::Others{.group = "a test", .self = self, .servers = {1, 2, 3}, .links = *links, .keep = 50, .tick = 20ms, .unknown = 1000ms};
    auto shards = Shards::open(dir, of, [](std::string_view, uint64_t) -> Expected<std::unique_ptr<Body>> { return std::make_unique<Echo>(); },
        [&](uint64_t shard, const Shard::Out& o) {
            PackReader r(o.bytes);
            const uint64_t attempt = r.number(), n = r.number();
            say(std::format("out {} {} {} {}", shard, o.number, attempt, n));
            return true;
        });
    if (!shards) {
        std::fprintf(stderr, "server %llu: %s\n", static_cast<unsigned long long>(self), std::string(shards.error().message()).c_str());
        return 3;
    }
    say("ready");
    std::atomic<bool> ends{};
    std::thread leaders([&] {
        std::array<uint64_t, 4> was{99, 99, 99, 99};
        while (!ends) {
            for (uint64_t i = 0; i < 4; i++) if (const uint64_t l = (*shards)->leader(i); std::exchange(was[i], l) != l) say(std::format("leads {} {}", i, l));
            std::this_thread::sleep_for(1ms);
        }
    });
    std::string text;
    char buffer[4096];
    int code = 0;
    for (bool more = true; more;) {
        const ssize_t n = ::read(from, buffer, sizeof(buffer));
        if (n <= 0) break;
        text.append(buffer, size_t(n));
        for (size_t end; more && (end = text.find('\n')) != std::string::npos; text.erase(0, end + 1)) {
            const std::string line = text.substr(0, end);
            unsigned long long a = 0, b = 0;
            if (std::sscanf(line.c_str(), "make %llu", &a) == 1) {
                (*shards)->make("echo@1", [&say, a](Expected<uint64_t> actor) { if (actor) say(std::format("made {} {}", a, *actor)); });
            }
            else if (std::sscanf(line.c_str(), "send %llu %llu", &a, &b) == 2) {
                PackWriter w;
                w.number(b);
                (*shards)->send(a, std::move(w.out), [&say, b](Expected<void> st) {
                    say(std::format("{} {}", st ? "done" : error_code(st.error()) == ErrorCode::REFUSED ? "refused" : "unknown", b));
                });
            }
            else if (line == "stop") {
                more = false;
                if (!(*shards)->stop()) code = 4;
            }
        }
    }
    ends = true;
    leaders.join();
    shards->reset();
    (*links)->stop();
    say("stopped");
    return code;
}

struct Process {
    pid_t pid{-1};
    int to{-1}, from{-1};
    std::thread reads;
    std::atomic<bool> ready{};
};

}

// Not a test: what the next one starts.
TEST_CASE("a server of the next test", "[.server]")
{
    const char* const what = std::getenv("MEMORIA_LINKS_SERVER");
    if (!what) return;
    unsigned self = 0, a = 0, b = 0, c = 0;
    int from = 0, to = 0, at = 0;
    REQUIRE(std::sscanf(what, "%u %u %u %u %d %d %n", &self, &a, &b, &c, &from, &to, &at) == 6);
    const int code = serve(self, what + at, {uint16_t(a), uint16_t(b), uint16_t(c)}, from, to);
    std::fflush(nullptr);
    ::_exit(code);
}

// SC1, SC5 with processes that are killed and stopped at random, on real files and connections.
TEST_CASE("three servers that are killed and stopped (SC1, SC5)", "[links][copies]")
{
    const char* const given = std::getenv("MEMORIA_TEST_SEED");
    BOTH_KINDS();
    const uint64_t seed = given ? std::strtoull(given, nullptr, 10) : std::random_device{}();
    INFO("seed " << seed);
    std::signal(SIGPIPE, SIG_IGN);
    const auto at = ports(3);
    const fs::path path = fs::temp_directory_path() / std::format("memoria-links-{}", ::getpid());
    fs::remove_all(path);
    fs::create_directories(path);

    std::mutex lock;
    std::condition_variable tells;
    std::array<Process, 3> servers;
    std::map<uint64_t, uint64_t> actors;                        // by shard
    std::map<uint64_t, char> state;                             // by attempt: ' ' asked, 'd', 'r', 'u'
    std::map<uint64_t, size_t> asked;                           // whom
    std::map<uint64_t, std::set<std::pair<uint64_t, uint64_t>>> out;
    std::map<std::pair<uint64_t, uint64_t>, std::string> said;
    std::array<uint64_t, 4> leader{};
    size_t differs = 0, again = 0;
    const auto heard = [&](size_t i, const std::string& line) {
        const std::lock_guard guard(lock);
        unsigned long long a = 0, b = 0, c = 0, d = 0;
        if (line == "ready") servers[i].ready = true;
        else if (std::sscanf(line.c_str(), "made %llu %llu", &a, &b) == 2) actors.emplace(shard_of(b), b);
        else if (std::sscanf(line.c_str(), "done %llu", &a) == 1) state[a] = 'd';
        else if (std::sscanf(line.c_str(), "refused %llu", &a) == 1) state[a] = 'r';
        else if (std::sscanf(line.c_str(), "unknown %llu", &a) == 1) state[a] = 'u';
        else if (std::sscanf(line.c_str(), "leads %llu %llu", &a, &b) == 2 && b) leader[a] = b;
        else if (std::sscanf(line.c_str(), "out %llu %llu %llu %llu", &a, &b, &c, &d) == 4) {
            out[c].emplace(a, b);
            const auto all = std::format("{} {}", c, d);
            const auto [it, is_new] = said.emplace(std::pair(a, b), all);
            again += !is_new;
            differs += it->second != all;
        }
        tells.notify_all();
    };
    const auto start = [&](size_t i) {
        int to[2], from[2];
        REQUIRE(::pipe2(to, O_CLOEXEC) == 0);
        REQUIRE(::pipe2(from, O_CLOEXEC) == 0);
        Process& p = servers[i];
        p.ready = false;
        const auto env = std::format("MEMORIA_LINKS_SERVER={} {} {} {} 3 4 {}", i + 1, at[0], at[1], at[2], (path / std::to_string(i + 1)).string());
        std::vector<char*> all{const_cast<char*>(env.c_str())};
#ifdef MEMORIA_LINKS_QUIC
        const auto with = std::format("MEMORIA_LINKS_KEYS={}", keys().dir.string());
        if (certified) all.push_back(const_cast<char*>(with.c_str()));
#endif
        for (char** e = environ; *e; e++) all.push_back(*e);
        all.push_back(nullptr);
        const char* const args[] = {"/proc/self/exe", "a server of the next test", nullptr};
        const pid_t parent = ::getpid();
        p.pid = ::fork();
        if (p.pid == 0) {
            ::prctl(PR_SET_PDEATHSIG, SIGKILL);
            if (::getppid() != parent) ::_exit(9);
            const int a = ::fcntl(to[0], F_DUPFD, 10), b = ::fcntl(from[1], F_DUPFD, 10);
            ::dup2(a, 3);
            ::dup2(b, 4);
            ::close_range(5, ~0u, 0);
            ::execve(args[0], const_cast<char* const*>(args), all.data());
            ::_exit(8);
        }
        ::close(to[0]);
        ::close(from[1]);
        {
            const std::lock_guard guard(lock);
            p.to = to[1];
        }
        p.from = from[0];
        p.reads = std::thread([&heard, i, fd = p.from] {
            std::string text;
            char buffer[65536];
            for (ssize_t n; (n = ::read(fd, buffer, sizeof(buffer))) > 0;) {
                text.append(buffer, size_t(n));
                size_t at = 0;
                for (size_t end; (end = text.find('\n', at)) != std::string::npos; at = end + 1) heard(i, text.substr(at, end - at));
                text.erase(0, at);
            }
        });
    };
    // What it was asked and did not say is not known.
    const auto end = [&](size_t i, bool kills) {
        Process& p = servers[i];
        int to;
        {
            const std::lock_guard guard(lock);
            to = std::exchange(p.to, -1);
        }
        if (kills) ::kill(p.pid, SIGKILL);
        else (void)!::write(to, "stop\n", 5);
        int status = 0;
        const bool ended = in(20s, [&] { return ::waitpid(p.pid, &status, WNOHANG) == p.pid; });
        if (!ended) {
            ::kill(p.pid, SIGKILL);
            ::waitpid(p.pid, &status, 0);
        }
        p.reads.join();
        ::close(to);
        ::close(p.from);
        const std::lock_guard guard(lock);
        for (const auto& [attempt, whom]: asked) if (whom == i && state[attempt] == ' ') state[attempt] = 'u';
        std::erase_if(asked, [&](const auto& x) { return x.second == i; });
        tells.notify_all();
        return ended && (kills ? WIFSIGNALED(status) : WIFEXITED(status) && WEXITSTATUS(status) == 0);
    };
    const auto tell = [&](size_t i, const std::string& line) {  // under the lock
        return servers[i].to >= 0 && ::write(servers[i].to, line.data(), line.size()) == ssize_t(line.size());
    };
    for (size_t i = 0; i < 3; i++) start(i);
    REQUIRE(in(30s, [&] { return std::ranges::all_of(servers, [](const auto& p) { return p.ready.load(); }); }));
    REQUIRE(in(30s, [&] {
        const std::lock_guard guard(lock);
        for (size_t i = 0; i < 3 && actors.size() < 4; i++) tell(i, "make 1\n");
        return actors.size() == 4;
    }));

    std::atomic<bool> stops{};
    uint64_t attempts = 0;
    std::atomic<uint64_t> longest{};
    std::vector<std::thread> clients;
    // Each waits till one is done or not known.
    const auto once = [&](uint64_t shard, std::mt19937_64& dice, std::chrono::seconds most) -> char {
        const auto till = std::chrono::steady_clock::now() + most;
        while (std::chrono::steady_clock::now() < till) {
            uint64_t attempt = 0;
            {
                std::unique_lock guard(lock);
                const size_t whom = leader[shard] && dice() % 2 ? leader[shard] - 1 : dice() % 3;
                attempt = ++attempts;
                state[attempt] = ' ';
                asked[attempt] = whom;
                if (!tell(whom, std::format("send {} {}\n", actors[shard], attempt))) {
                    state[attempt] = 'r';
                    asked.erase(attempt);
                }
                else {
                    tells.wait_until(guard, till, [&] { return state[attempt] != ' '; });
                    asked.erase(attempt);
                }
                if (const char s = state[attempt]; s != 'r') return s;
            }
            std::this_thread::sleep_for(1ms);
        }
        return 'r';
    };
    for (int k = 0; k < 8; k++) clients.emplace_back([&, k] {
        std::mt19937_64 dice(seed + uint64_t(k));
        while (!stops) {
            const auto began = std::chrono::steady_clock::now();
            (void)once(dice() % 4, dice, 30s);
            const uint64_t took = uint64_t((std::chrono::steady_clock::now() - began) / 1ms);
            for (uint64_t was = longest; was < took && !longest.compare_exchange_weak(was, took);) {}
        }
    });
    std::mt19937_64 dice(seed * 7);
    size_t killed = 0, stopped = 0, badly = 0;
    const auto till = std::chrono::steady_clock::now() + 12s;
    while (std::chrono::steady_clock::now() < till) {
        std::this_thread::sleep_for(std::chrono::milliseconds(300 + dice() % 900));
        const size_t one = dice() % 3;
        const bool kills = dice() % 3;
        badly += !end(one, kills);
        (kills ? killed : stopped)++;
        std::this_thread::sleep_for(std::chrono::milliseconds(dice() % 700));
        start(one);
        in(20s, [&] { return servers[one].ready.load(); });
    }
    stops = true;
    for (auto& t: clients) t.join();
    // A leader has handed on all when one more has gone out.
    std::array<uint64_t, 4> last{};
    for (uint64_t shard = 0; shard < 4; shard++) {
        CHECK(once(shard, dice, 30s) == 'd');
        last[shard] = attempts;
    }
    CHECK(in(10s, [&] {
        const std::lock_guard guard(lock);
        return std::ranges::all_of(last, [&](uint64_t a) { return out.contains(a); });
    }));
    for (size_t i = 0; i < 3; i++) badly += !end(i, false);
    fs::remove_all(path);
    const std::lock_guard guard(lock);
    size_t done = 0, refused = 0, unknown = 0, missing = 0, ghosts = 0, twice = 0, unanswered = 0;
    for (const auto& [a, s]: state) {
        done += s == 'd';
        refused += s == 'r';
        unknown += s == 'u';
        unanswered += s == ' ';
        missing += s == 'd' && !out.contains(a);
        ghosts += s == 'r' && out.contains(a);
    }
    for (const auto& [a, where]: out) twice += where.size() != 1;
    CAPTURE(attempts, done, refused, unknown, killed, stopped, longest, again);
    CHECK(badly == 0);
    CHECK(unanswered == 0);
    CHECK(missing == 0);
    CHECK(ghosts == 0);
    CHECK(twice == 0);
    CHECK(differs == 0);
    CHECK(done > 500);
    CHECK(killed + stopped > 4);
    CHECK(longest < 10'000);
}
