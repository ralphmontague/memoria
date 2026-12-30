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


#include <memoria/actors/hrpc_links.hpp>

#include "../lib/turn_log.hpp"
#include "wire.hpp"

#include <memoria/core/tools/sha256.hpp>
#include <memoria/fibers/alarm.hpp>
#include <memoria/fibers/condition_variable.hpp>
#include <memoria/fibers/fiber.hpp>
#include <memoria/fibers/mutex.hpp>
#include <memoria/hrpc/interface.hpp>
#include <memoria/reactor/application.hpp>
#include <memoria/reactor/hrpc/hrpc.hpp>
#include <memoria/reactor/reactor.hpp>

#include <atomic>
#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <deque>
#include <format>
#include <future>
#include <mutex>
#include <map>
#include <shared_mutex>
#include <utility>
#include <variant>

#include <elf.h>
#include <fcntl.h>
#include <gnu/libc-version.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

namespace memoria::actors {

namespace st = hrpc::st;
namespace rh = reactor::hrpc;
using std::chrono::milliseconds;

namespace {

// What a hello begins with, raised by hand when anything here changes.
constexpr uint64_t WIRE = 3;

// Till a connection is there, and till the other side has said who it is.
constexpr milliseconds OPENING{5000};

// Bytes of a channel that are under way. One batch is a small part of it.
constexpr uint64_t WINDOW = 16 << 20;

// What is larger goes in parts, and other messages between them: HRPC has a limit for one message, and a server that hears nothing of its leader while
// a large entry comes would elect another one.
constexpr size_t GIANT = WINDOW, PART = 1 << 20;

const hrpc::EndpointID& endpoint()
{
    static const auto id = hrpc::endpoint_id_of_name("memoria.actors.Links");
    return id;
}

// Of what is loaded of the program's file. What a debugger reads is most of it, says nothing of what runs, and took seconds of each start.
std::string program()
{
    const int fd = ::open("/proc/self/exe", O_RDONLY | O_CLOEXEC);
    struct stat s{};
    void* at = MAP_FAILED;
    if (fd >= 0 && ::fstat(fd, &s) == 0 && s.st_size > 0) {
        at = ::mmap(nullptr, size_t(s.st_size), PROT_READ, MAP_PRIVATE, fd, 0);
    }
    if (fd >= 0) {
        ::close(fd);
    }
    if (at == MAP_FAILED) {
        return "unknown";
    }
    const std::span file(static_cast<const uint8_t*>(at), size_t(s.st_size));
    std::vector<uint8_t> parts;
    const auto add = [&](std::span<const uint8_t> part) {
        const auto d = Sha256::hash(part);
        parts.insert(parts.end(), d.begin(), d.end());
    };
    Elf64_Ehdr head{};
    if (file.size() >= sizeof(head)) std::memcpy(&head, file.data(), sizeof(head));
    bool known = std::memcmp(head.e_ident, ELFMAG, SELFMAG) == 0 && head.e_ident[EI_CLASS] == ELFCLASS64 && head.e_phentsize == sizeof(Elf64_Phdr) &&
                 head.e_phoff <= file.size() && head.e_phnum * sizeof(Elf64_Phdr) <= file.size() - head.e_phoff;
    for (size_t i = 0; known && i < head.e_phnum; i++) {
        Elf64_Phdr p;
        std::memcpy(&p, file.data() + head.e_phoff + i * sizeof(p), sizeof(p));
        if (p.p_type != PT_LOAD) continue;
        known = p.p_offset <= file.size() && p.p_filesz <= file.size() - p.p_offset;
        // The first one has the file's header, which says where the parts that are not loaded are.
        const uint64_t skips = p.p_offset == 0 ? std::min<uint64_t>(sizeof(head), p.p_filesz) : 0;
        if (known) add(file.subspan(p.p_offset + skips, p.p_filesz - skips));
    }
    if (!known || parts.empty()) {
        parts.clear();
        add(file);
    }
    ::munmap(at, size_t(s.st_size));
    const auto digest = Sha256::hash(parts);
    std::string text;
    for (const uint8_t b: digest) {
        text += std::format("{:02x}", b);
    }
    return text;
}

}

std::string build_of_this_program()
{
    static const std::string all = [] {
        std::string cpu;
        for (const auto& [name, has]: {std::pair("avx2", __builtin_cpu_supports("avx2")), std::pair("fma", __builtin_cpu_supports("fma")), std::pair("avx512f", __builtin_cpu_supports("avx512f"))}) {
            cpu += has ? std::format(" {}", name) : std::string();
        }
        return std::format("program {}, a turn of version {}, glibc {}, cpu{}", program(), int(turn_log::VERSION), ::gnu_get_libc_version(), cpu);
    }();
    return all;
}

struct HrpcLinks::Impl: std::enable_shared_from_this<Impl> {
    struct Waits {
        uint64_t shard;
        std::variant<replication::Message, Bytes> what;     // the second one: a note
        size_t bytes;
    };
    // Another server, to send to.
    struct Peer {
        uint64_t id{};
        Address address;
        std::mutex lock;
        std::deque<Waits> queue;                // under the lock
        size_t bytes{};                         // likewise
        std::deque<Waits> giants;               // likewise; and what a shard sends after its giant, so that it does not come before it. The first one may be on its way
        size_t giants_bytes{};                  // likewise
        bool woken{};                           // likewise: its fiber knows of what is there
        std::atomic<bool> connected{};
        // The reactor's thread.
        bool gone{};                            // it is not one of us any more, or is elsewhere
        fibers::mutex mutex;
        fibers::condition_variable wakes;
        PoolSharedPtr<st::Session> session;
        std::string said;                       // the last refusal that was written
    };

    Settings settings;
    // Both are changed in the reactor's thread only, `peers` under the lock.
    std::map<uint64_t, std::shared_ptr<Peer>> peers;
    mutable std::shared_mutex peers_lock;
    std::atomic<bool> runs{};
    std::atomic<uint64_t> messages{}, batches{}, bytes{}, lost{}, came{}, refused{}, connections{};
    mutable std::mutex why_lock;
    std::string why;

    // The reactor's thread.
    Take take;
    Hear hear;
    PoolSharedPtr<st::EndpointRepository> endpoints;
    PoolSharedPtr<rh::TCPServer> server;
    std::map<const st::Session*, PoolSharedPtr<st::Session>> sessions;       // the pointers themselves compare as bool
    std::map<uint64_t, std::string> said;       // refused here
    bool closed{};
    size_t fibers{};
    fibers::mutex mutex;
    fibers::condition_variable ended;

    explicit Impl(Settings s): settings(std::move(s)) {}

    // In a fiber of the reactor's thread, from any other thread; waits for it.
    template <typename Fn>
    void there(Fn&& fn)
    {
        if (reactor::has_engine()) {
            (void)reactor::engine().run_at(settings.cpu, [&] {
                fn();
                return 0;
            });
            return;
        }
        std::promise<void> done;
        reactor::app().send_message(settings.cpu, reactor::make_one_way_lambda_message(settings.cpu, [&] {
            fn();
            done.set_value();
        }));
        done.get_future().get();
    }

    template <typename Fn>
    void fiber(Fn&& fn)
    {
        fibers++;
        fibers::fiber(fibers::attributes{"shards' links"}, [self = shared_from_this(), fn = std::forward<Fn>(fn)] {
            fn();
            if (--self->fibers == 0) {
                self->ended.notify_all();
            }
        }).detach();
    }

    void refusal(std::string& last, uint64_t peer, std::string text)
    {
        refused++;
        {
            const std::lock_guard guard(why_lock);
            why = text;
        }
        if (last != text) {
            std::fprintf(stderr, "actors: the server %" PRIu64 " and the server %" PRIu64 " are not connected: %s\n", settings.self, peer, text.c_str());
            last = std::move(text);
        }
    }

    // ---- What comes

    wire::Hello hello(uint64_t to) const { return {WIRE, settings.group, settings.self, to, settings.shards, settings.build}; }

    // None: it is one of us.
    std::optional<std::string> differs(const wire::Hello& h) const
    {
        if (h.version != WIRE) return std::format("one speaks the version {} and the other the version {}", h.version, WIRE);
        if (h.group != settings.group) return std::format("one is of the group \"{}\", the other of \"{}\"", h.group, settings.group);
        if (h.to != settings.self) return std::format("the server {} is called, and this is the server {}", h.to, settings.self);
        if (h.from == settings.self || !settings.servers.contains(h.from)) return std::format("the server {} is not one of the group \"{}\"", h.from, settings.group);
        if (h.shards != settings.shards) return std::format("one has {} shards, the other {}", h.shards, settings.shards);
        if (h.build != settings.build) return std::format("they are different builds: one is {}; the other is {}", h.build, settings.build);
        return std::nullopt;
    }
    static void limits(hrpc::ProtocolConfig& c)
    {
        c.set_channel_buffer_size(WINDOW);
        c.set_max_message_bytes(hrpc::MESSAGE_SIZE_LIMIT);      // an entry may be large
    }

    Expected<hrpc::Response> serve(const PoolSharedPtr<st::Context>& ctx)
    {
        const auto no = [](std::string text) { return hrpc::interface_refusal(hrpc::HrpcErrors::REFUSED, text); };
        if (ctx->input_channels() != 1) {
            return no("a call without a stream");
        }
        const auto from = ctx->input_channel(0);
        hrpc::Message m;
        LOGOS_TRY(const bool any, from->pop(m));
        const auto h = any ? wire::Hello::of(wire::bytes_of(m), WIRE) : std::nullopt;
        if (!h) {
            return no("no hello");
        }
        if (closed) {
            return no("the server stops");
        }
        if (auto why = differs(*h)) {
            refusal(said[h->from], h->from, *why);
            return no(std::move(*why));
        }
        said.erase(h->from);
        Bytes parts;
        while (true) {
            LOGOS_TRY(const bool more, from->pop(m));
            if (!more || closed) {
                return hrpc::Response::ok();
            }
            if (!settings.servers.contains(h->from)) {
                return no(std::format("the server {} is not one of the group \"{}\" any more", h->from, settings.group));
            }
            auto batch = wire::bytes_of(m);
            const uint8_t is = batch.empty() ? 0xff : batch[0];
            if (is > wire::END) {
                return no("a damaged message");
            }
            batch = batch.subspan(1);
            Bytes giant;
            if (is != wire::WHOLE) {
                parts.insert(parts.end(), batch.begin(), batch.end());
                if (is == wire::PART) {
                    continue;
                }
                giant = std::exchange(parts, {});
                batch = giant;
            }
            const bool good = wire::unpack(batch, [&](uint64_t shard, replication::Message&& one) {
                if (shard < settings.shards) {
                    came++;
                    one.from = h->from;
                    one.to = settings.self;
                    take(shard, std::move(one));
                }
            }, [&](uint64_t shard, Bytes&& note) {
                if (shard < settings.shards) {
                    came++;
                    hear(h->from, shard, std::move(note));
                }
            });
            if (!good) {
                return no("a damaged message");
            }
        }
    }

    void accept()
    {
        while (!closed) {
            auto s = server->new_session();
            if (!s) {
                break;
            }
            run(*s);
        }
    }
    void run(const PoolSharedPtr<st::Session>& s)
    {
        sessions.emplace(s.get(), s);
        connections++;
        fiber([this, s] {
            (void)s->handle_messages();
            sessions.erase(s.get());
            connections--;
        });
    }

    // ---- What goes

    void talk(const std::shared_ptr<Peer>& of)
    {
        Peer& p = *of;
        auto pause = settings.pause;
        const auto over = [&] { return closed || p.gone; };
        while (!over()) {
            const bool good = talk_once(of);
            p.connected = false;
            p.session.reset();
            {
                const std::lock_guard guard(p.lock);
                lost += p.queue.size() + p.giants.size();
                p.queue.clear();
                p.giants.clear();
                p.bytes = p.giants_bytes = 0;
            }
            pause = good ? settings.pause : std::min(pause * 2, settings.longest);
            std::unique_lock guard(p.mutex);
            p.wakes.wait_for(guard, pause, over);
        }
    }
    // One connection, to its end. False: there was none.
    bool talk_once(const std::shared_ptr<Peer>& of)
    {
        Peer& p = *of;
        auto config = hrpc::TCPClientSocketConfig::of_host(U8StringView(p.address.host), p.address.port);
        config.set_connect_timeout(OPENING);
        limits(config);
        auto s = rh::open_tcp_session(config, endpoints);
        if (!s || closed || p.gone) {
            return false;
        }
        p.session = *s;
        run(p.session);
        const auto ready = [&] {
            const fibers::Alarm alarm(OPENING, [s = p.session] { s->terminate("it does not answer"); });
            return p.session->ready();
        }();
        if (!ready) {
            return false;
        }
        auto rq = hrpc::Request::make();
        rq.set_output_channels(1);
        auto call = p.session->call(endpoint(), rq);
        if (!call) {
            return false;
        }
        (*call)->on_complete([of](auto&&...) { of->wakes.notify_all(); });      // maybe when this is over
        const auto to = (*call)->output_channel(0);
        bool good = bool(to->push(wire::message(hello(p.id).bytes())));
        p.connected = good;
        const auto pack = [](circuit::PackWriter& w, const Waits& one) {
            if (const auto* const m = std::get_if<replication::Message>(&one.what)) {
                wire::pack(w, one.shard, *m);
            }
            else {
                wire::pack_note(w, one.shard, std::get<Bytes>(one.what));
            }
        };
        Bytes giant;                // the first of p.giants, if it is on its way, and how much of it went
        size_t went = 0;
        while (good && !closed && !(*call)->is_completed()) {
            std::vector<uint8_t> batch;
            const Waits* next = nullptr;        // only this fiber takes it away, and the others add behind it
            {
                const std::lock_guard guard(p.lock);
                circuit::PackWriter w;
                w.byte(wire::WHOLE);
                while (!p.queue.empty() && (w.out.size() == 1 || w.out.size() + p.queue.front().bytes <= settings.batch)) {
                    pack(w, p.queue.front());
                    p.bytes -= p.queue.front().bytes;
                    p.queue.pop_front();
                    messages++;
                }
                if (w.out.size() > 1) {
                    batch = std::move(w.out);
                }
                if (giant.empty() && !p.giants.empty()) {
                    next = &p.giants.front();
                }
                p.woken = !batch.empty() || !p.giants.empty();
            }
            if (next) {
                circuit::PackWriter w;
                pack(w, *next);
                giant = std::move(w.out);
                went = 0;
            }
            if (!giant.empty()) {
                const size_t size = std::min(PART, giant.size() - went);
                const bool last = went + size == giant.size();
                Bytes part;
                part.reserve(size + 1);
                part.push_back(last ? wire::END : wire::PART);
                part.insert(part.end(), giant.begin() + went, giant.begin() + went + size);
                went += size;
                bytes += part.size();
                good = bool(to->push(wire::message(part)));
                if (last) {
                    giant = {};
                    const std::lock_guard guard(p.lock);
                    p.giants_bytes -= p.giants.front().bytes;
                    p.giants.pop_front();
                    messages++;
                }
                if (!good || batch.empty()) {
                    continue;
                }
            }
            if (batch.empty()) {
                std::unique_lock guard(p.mutex);
                p.wakes.wait(guard, [&] { return closed || (*call)->is_completed() || p.session->is_closed() || has_some(p); });
                good = !p.session->is_closed();
                continue;
            }
            batches++;
            bytes += batch.size();
            good = bool(to->push(wire::message(batch)));
        }
        if ((*call)->is_completed()) {
            const auto r = (*call)->response();
            const bool other = r && r->status_code() == hrpc::StatusCode::ERROR;
            if (other || (!r && error_code(r.error()) == ErrorCode::REFUSED)) {          // what no() says comes as the latter
                refusal(p.said, p.id, other ? std::string(r->error().description()) : std::string(r.error().message()));
                (void)p.session->close();
                return false;
            }
        }
        (void)to->close();
        (void)p.session->close();
        return true;
    }
    static bool has_some(Peer& p)
    {
        const std::lock_guard guard(p.lock);
        return p.woken;
    }

    // In any thread.
    void send(uint64_t shard, replication::Message&& m)
    {
        const uint64_t to = m.to;
        const size_t size = wire::size_of(m);
        const bool large = m.count || m.kind == replication::Message::Kind::PIECE;
        put(to, {shard, std::move(m), size}, large);
    }
    void tell(uint64_t to, uint64_t shard, Bytes&& note)
    {
        const size_t size = 16 + note.size();
        put(to, {shard, std::move(note), size}, true);
    }
    // `large`: it is the first to be lost.
    void put(uint64_t to, Waits&& what, bool large)
    {
        const std::shared_ptr<Peer> to_it = peer(to);
        if (!runs || !to_it || !to_it->connected) {
            lost++;
            return;
        }
        Peer& p = *to_it;
        const size_t size = what.bytes;
        {
            const std::lock_guard guard(p.lock);
            const bool behind = large && std::ranges::any_of(p.giants, [&](const Waits& w) { return w.shard == what.shard && w.what.index() == what.what.index(); });
            const bool giant = size > GIANT || behind;
            size_t& had = giant ? p.giants_bytes : p.bytes;
            // One that is larger than all that may wait goes when nothing else does: it will not be smaller the next time. A leader that hears that a server
            // lacks a giant gives it once more, while it is on its way.
            const size_t most = settings.waiting + (giant && had ? p.giants.front().bytes : 0);     // what waits behind the one on its way
            if ((had && had + size > most && (large || had > 2 * settings.waiting)) || (behind && size > GIANT)) {
                lost++;
                return;
            }
            (giant ? p.giants : p.queue).push_back(std::move(what));
            had += size;
            if (std::exchange(p.woken, true)) {
                return;
            }
        }
        reactor::app().send_message(settings.cpu, reactor::make_one_way_lambda_message(settings.cpu, [self = shared_from_this(), to_it] { to_it->wakes.notify_all(); }));
    }
    std::shared_ptr<Peer> peer(uint64_t id) const
    {
        const std::shared_lock guard(peers_lock);
        const auto it = peers.find(id);
        return it == peers.end() ? nullptr : it->second;
    }
    static Expected<void> are_addresses(const std::map<uint64_t, Address>& servers)
    {
        for (const auto& [id, address]: servers) {
            if (!reactor::parse_ipv4(U8StringView(address.host))) {
                return make_error(ErrorCode::INVALID_ARGUMENT, "the server {} is at \"{}\", which is no IPv4 address", id, address.host);
            }
        }
        return {};
    }
    // Before the start, or in the reactor's thread.
    void set_servers(std::map<uint64_t, Address> servers)
    {
        std::vector<std::shared_ptr<Peer>> old, fresh;
        {
            const std::lock_guard guard(peers_lock);
            std::erase_if(peers, [&](const auto& x) {
                const auto it = servers.find(x.first);
                if (it != servers.end() && it->second == x.second->address) {
                    return false;
                }
                old.push_back(x.second);
                return true;
            });
            for (const auto& [id, address]: servers) {
                if (id != settings.self && !peers.contains(id)) {
                    auto p = std::make_shared<Peer>();
                    p->id = id;
                    p->address = address;
                    fresh.push_back(p);
                    peers.emplace(id, std::move(p));
                }
            }
        }
        settings.servers = std::move(servers);
        for (const auto& p: old) {
            p->gone = true;
            if (p->session) {                   // that ends talk_once(), which may wait for one that takes nothing
                p->session->terminate("the server is not one of the group any more, or is elsewhere");
            }
            p->wakes.notify_all();
        }
        if (runs) {
            for (const auto& p: fresh) {
                fiber([this, p] { talk(p); });
            }
        }
    }

    Expected<void> start(Take t, Hear h)
    {
        Expected<void> st{};
        there([&] {
            st = [&]() -> Expected<void> {
                take = std::move(t);
                hear = std::move(h);
                closed = false;
                endpoints = st::EndpointRepository::make();
                endpoints->add_handler(endpoint(), [this](PoolSharedPtr<st::Context> ctx) { return serve(ctx); });
                const Address& own = settings.servers.at(settings.self);
                auto config = hrpc::TCPServerSocketConfig::of_host(U8StringView(own.host), own.port);
                limits(config);
                LOGOS_TRY(server, rh::make_tcp_server(config, endpoints));
                LOGOS_TRY_VOID(server->listen());
                fiber([this] { accept(); });
                for (const auto& [id, p]: peers) {
                    fiber([this, p] { talk(p); });
                }
                return {};
            }();
        });
        runs = bool(st);
        return st;
    }
    void stop() noexcept
    {
        if (!runs.exchange(false)) {
            return;
        }
        there([&] {
            closed = true;
            (void)server->stop(milliseconds(0));
            for (const auto& [at, s]: std::vector<std::pair<const st::Session*, PoolSharedPtr<st::Session>>>(sessions.begin(), sessions.end())) {
                s->terminate("the server stops");
            }
            for (const auto& [id, p]: peers) {
                p->wakes.notify_all();
            }
            std::unique_lock guard(mutex);
            ended.wait(guard, [&] { return fibers == 0; });
            server.reset();
            endpoints.reset();
            take = {};
            hear = {};
        });
    }
};

HrpcLinks::HrpcLinks(std::shared_ptr<Impl> impl) noexcept: impl_(std::move(impl)) {}
HrpcLinks::~HrpcLinks() noexcept { impl_->stop(); }

Expected<std::shared_ptr<HrpcLinks>> HrpcLinks::make(Settings s)
{
    if (!s.plain) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "the servers' connections are not protected: whoever reaches a port is believed. Settings::plain says that this is known");
    }
    if (!s.servers.contains(s.self) || s.group.empty() || !s.shards) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "the way to other servers needs the group's name, how many shards there are, and all addresses, this server's among them");
    }
    if (s.build.empty()) {
        s.build = build_of_this_program();
    }
    auto impl = std::make_shared<Impl>(std::move(s));
    LOGOS_TRY_VOID(Impl::are_addresses(impl->settings.servers));
    impl->set_servers(impl->settings.servers);
    return std::shared_ptr<HrpcLinks>(new HrpcLinks(std::move(impl)));
}

Expected<void> HrpcLinks::start(Take take, Hear hear) { return impl_->start(std::move(take), std::move(hear)); }
void HrpcLinks::send(uint64_t shard, replication::Message message) { impl_->send(shard, std::move(message)); }
void HrpcLinks::tell(uint64_t to, uint64_t shard, std::vector<uint8_t> note) { impl_->tell(to, shard, std::move(note)); }
void HrpcLinks::stop() noexcept { impl_->stop(); }

Expected<void> HrpcLinks::set_servers(std::map<uint64_t, Address> servers)
{
    LOGOS_TRY_VOID(Impl::are_addresses(servers));
    Expected<void> st{};
    const auto set = [&] {
        const uint64_t self = impl_->settings.self;
        if (const auto own = servers.find(self); own == servers.end() || own->second != impl_->settings.servers.at(self)) {
            st = make_error(ErrorCode::INVALID_ARGUMENT, "the server {} is to be among the addresses, with its own one", self);
            return;
        }
        impl_->set_servers(std::move(servers));
    };
    impl_->runs ? impl_->there(set) : set();
    return st;
}

HrpcLinks::Stats HrpcLinks::stats() const
{
    const std::lock_guard guard(impl_->why_lock);
    return {impl_->messages, impl_->batches, impl_->bytes, impl_->lost, impl_->came, impl_->refused, impl_->why, impl_->connections};
}

bool HrpcLinks::connected(uint64_t server) const noexcept
{
    const auto p = impl_->peer(server);
    return p && p->connected;
}

}
