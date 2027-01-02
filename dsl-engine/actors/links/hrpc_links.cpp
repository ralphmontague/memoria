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
#ifdef MEMORIA_LINKS_QUIC
#include <memoria/quic/tls.hpp>
#include <memoria/reactor/hrpc/quic.hpp>

#include <openssl/crypto.h>
#include <openssl/evp.h>
#endif

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <deque>
#include <format>
#include <fstream>
#include <future>
#include <iterator>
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
constexpr uint64_t WIRE = 4;

// Till a connection is there, and till the other side has said who it is.
constexpr milliseconds OPENING{5000};
// The same for QUIC's handshake, where nobody says that a port is not there. It asks at once, after 1 s and after 3 s; then another try is as good.
constexpr milliseconds HANDSHAKE{3000};
// For the addresses of a name. Who was somewhere before is looked for there after the shorter time.
constexpr milliseconds NAMING{5000}, NAMING_AGAIN{1000};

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

bool plain(const HrpcLinks::Settings& s) { return s.certificate.empty(); }

// What a server's certificate has to say.
const std::string& name_of(const HrpcLinks::Address& a) { return a.name.empty() ? a.host : a.name; }

// Names are the same whatever the case of their letters is.
std::string lower(std::string_view name)
{
    std::string s(name);
    for (char& c: s) if (c >= 'A' && c <= 'Z') c = char(c + 32);
    return s;
}

// Exactly this name, and no pattern: with "*.lab" each server could be any other one.
bool has_name(const st::PeerIdentity& who, std::string_view name)
{
    const bool is_address = bool(reactor::parse_ipv4(U8StringView(name)));
    const std::string_view kind = is_address ? "IP Address:" : "DNS:";
    return std::ranges::any_of(who.names, [&](std::string_view one) {
        return one.starts_with(kind) && lower(one.substr(kind.size())) == lower(name);
    });
}
std::string names_of(const st::PeerIdentity& who)
{
    std::string all;
    for (const auto& n: who.names) all += (all.empty() ? "" : ", ") + n;
    return all.empty() ? std::string("no name") : all;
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
        // Of a host that is a name.
        struct Asked {
            bool done{};
            Expected<std::vector<reactor::IPAddress>> got;
        };
        Address called;                         // where the last try was: `address`, or where it says that it is
        bool elsewhere{};                       // the next one goes to the latter, if that is another place
        bool again{};                           // it said so just now
        std::shared_ptr<Asked> asked;           // what is not answered yet, or was too late for the last try
        std::vector<reactor::IPAddress> known;  // the last answer, in order
        size_t turn{};                          // which one of them is next, and stays while it is good
        std::string unknown;                    // what was written of the name
        reactor::IPAddress at;                  // where the last try went
        std::string said;                       // the last refusal that was written
        std::chrono::steady_clock::time_point looked{};         // when its certificate was looked up again
        std::optional<Certificate> shows;       // under `lock`: its certificate
    };

    Settings settings;
#ifdef MEMORIA_LINKS_QUIC
    // What the files say.
    struct Files {
        std::shared_ptr<quic::TlsContext> as_server, as_client;
        std::string secret;                     // of the port, made of the key
        Certificate is;
    };
    Files files;                                // after the start the reactor's thread, but for `is`, which is under why_lock
    std::mutex reads_files;
    PoolSharedPtr<rh::QuicServer> port;
    fibers::condition_variable looks;
    std::optional<std::chrono::steady_clock::time_point> handshake_said;    // the reactor's thread
#endif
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
    PoolSharedPtr<st::Server> server;
    std::map<const st::Session*, PoolSharedPtr<st::Session>> sessions;       // the pointers themselves compare as bool
    std::map<uint64_t, std::string> said;       // refused here
    std::map<const st::Session*, uint64_t> heard;       // whose sessions those are that were let in
    // Where the servers that talk to this one say that they are. Who moved knows it first: the list with its new address may have been confirmed by others, and if
    // this server can't answer it there, those two may be unable to confirm anything. It counts as long as that connection does.
    struct Says {
        const st::Session* in;
        Address at;
    };
    std::map<uint64_t, Says> says;
    bool closed{};
    size_t fibers{};
    fibers::mutex mutex;
    fibers::condition_variable ended;

    const Address own;
    const std::string own_name;
    bool talks{};               // in the reactor's thread: it has begun, and each new server gets a fiber

    explicit Impl(Settings s): settings(std::move(s)), own(settings.servers.at(settings.self)), own_name(name_of(own)) {}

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
    // The same without waiting.
    template <typename Fn>
    void there_soon(Fn fn)
    {
        if (reactor::has_engine()) reactor::engine().run_at_async(settings.cpu, std::move(fn));
        else reactor::app().send_message(settings.cpu, reactor::make_one_way_lambda_message(settings.cpu, std::move(fn)));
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
        trouble(last, peer, std::move(text));
    }
    void trouble(std::string& last, uint64_t peer, std::string text)
    {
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

    wire::Hello hello(uint64_t to) const { return {WIRE, settings.group, settings.self, to, settings.shards, settings.build, own.host, own.port}; }

    using Who = Optional<st::PeerIdentity>;
    // Whether the one with this certificate is the server of this number.
    bool is_it(uint64_t server, const Who& who) const
    {
        if (plain(settings)) return true;
        const auto it = settings.servers.find(server);
        return it != settings.servers.end() && who && has_name(*who, name_of(it->second));
    }
    std::string another(uint64_t server, const Who& who) const
    {
        const auto it = settings.servers.find(server);
        return std::format("the server {} is to have a certificate of \"{}\", and this one is of {}", server, it == settings.servers.end() ? "" : name_of(it->second),
                           who ? names_of(*who) : std::string("nobody"));
    }
    bool removed(uint64_t server) const { return server && server <= settings.highest && !settings.servers.contains(server); }
    std::string stranger(uint64_t server) const
    {
        return removed(server) ? std::format("the server {} was removed from the group \"{}\"", server, settings.group)
                               : std::format("the server {} is not one of the group \"{}\"", server, settings.group);
    }
    // None: it is one of us.
    std::optional<std::string> differs(const wire::Hello& h, const Who& who) const
    {
        if (h.version != WIRE) return std::format("one speaks the version {} and the other the version {}", h.version, WIRE);
        if (h.group != settings.group) return std::format("one is of the group \"{}\", the other of \"{}\"", h.group, settings.group);
        if (h.to != settings.self) return std::format("the server {} is called, and this is the server {}", h.to, settings.self);
        if (h.from == settings.self || !settings.servers.contains(h.from)) return stranger(h.from);
        if (!is_it(h.from, who)) return another(h.from, who);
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
        // Of this group, and called by the right name: DENIED says to the server `from` that it was removed.
        const auto no_more = [&](const wire::Hello& h, std::string text) {
            const bool gone = h.version == WIRE && h.group == settings.group && h.to == settings.self && removed(h.from);
            return gone ? hrpc::interface_refusal(hrpc::HrpcErrors::DENIED, text) : no(std::move(text));
        };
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
        const Who who = ctx->session()->peer_identity();
        if (auto why = differs(*h, who)) {
            refusal(said[h->from], h->from, *why);
            return no_more(*h, std::move(*why));
        }
        said.erase(h->from);
        const auto* const session = ctx->session().get();
        heard[session] = h->from;
        if (h->port && h->port < 65536 && is_host(h->host)) {
            says[h->from] = {session, {h->host, uint16_t(h->port), {}}};
            if (const auto p = peer(h->from); p && !p->connected && !one_place(p->address, {h->host, uint16_t(h->port), {}})) {
                p->elsewhere = p->again = true;
                p->wakes.notify_all();
            }
        }
        struct Forgets {
            Impl& all;
            const st::Session* one;
            uint64_t from;
            ~Forgets()
            {
                all.heard.erase(one);
                if (const auto it = all.says.find(from); it != all.says.end() && it->second.in == one) all.says.erase(it);
            }
        } const forgets{*this, session, h->from};
        Bytes parts;
        while (true) {
            LOGOS_TRY(const bool more, from->pop(m));
            if (!more || closed) {
                return hrpc::Response::ok();
            }
            if (!settings.servers.contains(h->from)) {
                return no_more(*h, stranger(h->from));
            }
            if (!is_it(h->from, who)) {
                return no(another(h->from, who));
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
            if (s) {
                run(*s);
            }
            else if (error_code(s.error()) == ErrorCode::CLOSED) {
                break;
            }
            else {                              // one that went meanwhile, or no more files: the next one is taken
                fibers::this_fiber::sleep_for(settings.pause);
            }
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

    static bool one_place(const Address& a, const Address& b) { return a.host == b.host && a.port == b.port; }
    // The list comes first: behind a port that is forwarded a server does not know where the others reach it. The name of its certificate is that of the list,
    // whatever it says itself.
    Address where_to(const Peer& p) const
    {
        const auto it = says.find(p.id);
        return it == says.end() || !p.elsewhere || one_place(it->second.at, p.address) ? p.address : Address{it->second.at.host, it->second.at.port, name_of(p.address)};
    }

    // Where to look for it now. None: nobody knows. Names are asked for in another thread, and who asked does not wait for long: a server of names that is gone
    // takes half a minute, and the one that is called may be where it was.
    std::optional<reactor::IPAddress> where_is(const std::shared_ptr<Peer>& of)
    {
        Peer& p = *of;
        const std::string host = p.called.host;
        if (const auto ip = reactor::parse_ipv4(U8StringView(host))) {
            return *ip;
        }
        if (!p.asked) {
            p.asked = std::make_shared<Peer::Asked>();
            // Nobody waits for this fiber, so it has nothing of this object.
            fibers::fiber(fibers::attributes{"a server's name"}, [of, a = p.asked, host, lookup = settings.lookup] {
                a->got = reactor::engine().run_in_thread_pool([&] { return lookup ? lookup(host) : reactor::lookup_ipv4(host); });
                a->done = true;
                of->wakes.notify_all();
            }).detach();
        }
        const auto a = p.asked;
        {
            std::unique_lock guard(p.mutex);
            p.wakes.wait_for(guard, p.known.empty() ? NAMING : NAMING_AGAIN, [&] { return a->done || closed || p.gone; });
        }
        if (closed || p.gone) {
            return std::nullopt;
        }
        std::string why;
        if (!a->done) {
            why = std::format("nobody says yet where \"{}\" is", host);
        }
        else {
            p.asked.reset();
            if (a->got && !a->got->empty()) {
                // In an order of their own, since servers of names change it with each answer.
                p.known = std::move(*a->got);
                std::ranges::sort(p.known, {}, [](const reactor::IPAddress& ip) { return ntohl(ip.to_in_addr().s_addr); });
                p.unknown.clear();
            }
            else {
                why = a->got ? std::format("the name \"{}\" has no address", host) : std::string(a->got.error().message());
            }
        }
        if (!why.empty()) {
            trouble(p.unknown, p.id, p.known.empty() ? why : std::format("{}. It is looked for where it was, at {}", why, p.known[p.turn % p.known.size()].to_string()));
        }
        if (p.known.empty()) {
            return std::nullopt;
        }
        return p.known[p.turn % p.known.size()];
    }

    void talk(const std::shared_ptr<Peer>& of)
    {
        Peer& p = *of;
        auto pause = settings.pause;
        const auto over = [&] { return closed || p.gone; };
        while (!over()) {
            const auto began = std::chrono::steady_clock::now();
            const bool good = talk_once(of);
            p.connected = false;
            p.session.reset();
            if (good) {
                p.said.clear();
            }
            else {
                p.turn++;
                p.elsewhere = one_place(p.called, p.address);
            }
            {
                const std::lock_guard guard(p.lock);
                lost += p.queue.size() + p.giants.size();
                p.queue.clear();
                p.giants.clear();
                p.bytes = p.giants_bytes = 0;
            }
            pause = good ? settings.pause : std::min(pause * 2, settings.longest);
            // A try that took its time was a pause.
            const auto took = std::chrono::duration_cast<milliseconds>(std::chrono::steady_clock::now() - began);
            std::unique_lock guard(p.mutex);
            p.wakes.wait_for(guard, good ? pause : std::max(settings.pause, pause - took), [&] { return over() || p.again; });
            if (std::exchange(p.again, false)) pause = settings.pause;
        }
    }
#ifdef MEMORIA_LINKS_QUIC
    static rh::QuicSessionOptions quic_options()
    {
        rh::QuicSessionOptions o;
        o.channel_window_bytes = WINDOW;
        o.max_channel_streams = 4;              // its control stream and that of the one call
        o.max_concurrent_calls = 2;
        o.max_message_bytes = hrpc::MESSAGE_SIZE_LIMIT;
        return o;
    }
    // A connection to the server that it is for, where it was found last, and nothing said yet.
    Expected<PoolSharedPtr<st::Session>> handshake(const std::shared_ptr<Peer>& of)
    {
        Peer& p = *of;
        rh::QuicClientOptions o;
        o.session = quic_options();
        o.address = p.at;
        o.port = p.called.port;
        o.quic.tls = files.as_client;
        o.quic.server_name = name_of(p.address);
        o.quic.idle_timeout = settings.silence;
        o.quic.handshake_timeout = HANDSHAKE;
        o.quic.max_stream_window = WINDOW;
        o.quic.max_connection_window = o.session.connection_window();
        o.quic.wait_confirmed = true;
        o.quic.gives_up = [this, of] { return closed || of->gone; };
        auto s = rh::open_quic_session(std::move(o), endpoints);
        if (!s) {
            return s;
        }
        // The name was looked at by TLS, which takes patterns too.
        const Who who = (*s)->peer_identity();
        if (!is_it(p.id, who)) {
            (void)(*s)->close();
            return make_error(ErrorCode::TLS, "{}", another(p.id, who));
        }
        const std::lock_guard guard(p.lock);
        p.shows = Certificate{who->not_before, who->not_after};
        return s;
    }
    Expected<PoolSharedPtr<st::Session>> open_quic(const std::shared_ptr<Peer>& of)
    {
        auto s = handshake(of);
        if (!s && error_code(s.error()) == ErrorCode::TLS) {
            refusal(of->said, of->id, to_string(s.error()));
        }
        return s;
    }
    Expected<PoolSharedPtr<st::Server>> quic_server(const Address& own)
    {
        rh::QuicServerConfig c;
        c.session = quic_options();
        c.secret = files.secret;
        c.quic.address = *reactor::parse_ipv4(U8StringView(settings.listen));
        c.quic.port = own.port;
        c.quic.tls = files.as_server;
        c.quic.idle_timeout = settings.silence;
        c.quic.handshake_timeout = HANDSHAKE;
        c.quic.max_stream_window = WINDOW;
        c.quic.max_connection_window = c.session.connection_window();
        c.on_error = [this](const Error& e) {
            if (error_code(e) != ErrorCode::TLS) return;
            refused++;
            const std::string text = to_string(e);
            {
                const std::lock_guard guard(why_lock);
                why = text;
            }
            // Who it is, is not known, and each try comes from another port: so once a minute.
            if (const auto now = std::chrono::steady_clock::now(); !handshake_said || now - *handshake_said > std::chrono::minutes(1)) {
                handshake_said = now;
                std::fprintf(stderr, "actors: the server %" PRIu64 " refused a connection: %s\n", settings.self, text.c_str());
            }
        };
        LOGOS_TRY(auto s, rh::make_quic_server(std::move(c), endpoints));
        LOGOS_TRY_VOID(s->listen());
        port = s;
        return PoolSharedPtr<st::Server>(s);
    }
    // What the others show now (certificates()). That also tells whether a new connection would be taken.
    void look_again()
    {
        std::unique_lock guard(mutex);
        while (!looks.wait_for(guard, std::chrono::seconds(1), [&] { return closed; })) {
            guard.unlock();
            std::vector<std::shared_ptr<Peer>> all;
            for (const auto& [id, p]: peers) all.push_back(p);
            for (const auto& p: all) {
                const auto shows = [&] {
                    const std::lock_guard one(p->lock);
                    return p->shows;
                }();
                const auto now = std::chrono::system_clock::now();
                if (closed || p->gone || !p->connected || !shows) continue;
                const auto left = std::chrono::abs(std::chrono::duration_cast<std::chrono::seconds>(shows->until - now));
                const auto wait = std::clamp<std::chrono::seconds>(left / 10, std::chrono::seconds(5), std::chrono::minutes(10));
                if (std::chrono::steady_clock::now() - p->looked < wait) continue;
                if (auto s = handshake(p)) (void)(*s)->close();
                p->looked = std::chrono::steady_clock::now();
            }
            guard.lock();
        }
    }
#endif
    Expected<PoolSharedPtr<st::Session>> open(const std::shared_ptr<Peer>& of)
    {
        if (const Address to = std::exchange(of->called, where_to(*of)); to.host != of->called.host) {
            of->asked.reset();
            of->known.clear();
            of->unknown.clear();
            of->turn = 0;
        }
        const auto at = where_is(of);
        if (!at) {
            return make_error(ErrorCode::IO, "nobody knows where \"{}\" is", of->called.host);
        }
        of->at = *at;
#ifdef MEMORIA_LINKS_QUIC
        if (!plain(settings)) {
            return open_quic(of);
        }
#endif
        auto config = hrpc::TCPClientSocketConfig::of_host(U8String(at->to_string()), of->called.port);
        config.set_connect_timeout(OPENING);
        config.set_peer_timeout(settings.silence);
        limits(config);
        return rh::open_tcp_session(config, endpoints);
    }
    Expected<PoolSharedPtr<st::Server>> listens()
    {
        const Address& own = settings.servers.at(settings.self);
#ifdef MEMORIA_LINKS_QUIC
        if (!plain(settings)) {
            return quic_server(own);
        }
#endif
        auto config = hrpc::TCPServerSocketConfig::of_host(U8StringView(settings.listen), own.port);
        config.set_peer_timeout(settings.silence);
        limits(config);
        LOGOS_TRY(auto s, rh::make_tcp_server(config, endpoints));
        LOGOS_TRY_VOID(s->listen());
        return PoolSharedPtr<st::Server>(s);
    }
    // One connection, to its end. False: there was none.
    bool talk_once(const std::shared_ptr<Peer>& of)
    {
        Peer& p = *of;
        auto s = open(of);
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
        p.looked = std::chrono::steady_clock::now();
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
                if (settings.removed && other && says_removed(r->error())) settings.removed(p.id);
                refusal(p.said, p.id, other ? std::string(r->error().description()) : std::string(r.error().message()));
                (void)p.session->close();
                return false;
            }
        }
        (void)to->close();
        (void)p.session->close();
        return true;
    }
    static bool says_removed(const hrpc::ResponseError& e)
    {
        const auto code = e.type() == hrpc::ErrorType::HRPC ? e.get(hrpc::HrpcError::CODE) : std::nullopt;
        const auto value = code ? code->as_i64() : std::nullopt;
        return value && *value == int64_t(hrpc::HrpcErrors::DENIED);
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
            if (auto r = is_host(address.host); !r) {
                return make_error(ErrorCode::INVALID_ARGUMENT, "the server {}: {}", id, r.error().message());
            }
        }
        return {};
    }
#ifdef MEMORIA_LINKS_QUIC
    // As PostgreSQL has it: a key that others can read is none. One of root's may be for a group.
    static Expected<void> is_secret(const std::string& key)
    {
        struct ::stat s{};
        if (::stat(key.c_str(), &s) != 0) {
            return make_error(ErrorCode::IO, "{}: {}", key, std::strerror(errno));
        }
        if (s.st_uid != 0 && s.st_uid != ::geteuid()) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "the key {} belongs to another user", key);
        }
        if (s.st_mode & (s.st_uid == ::geteuid() ? 077 : 037)) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "others can read the key {}, so it may be known: chmod 600", key);
        }
        return {};
    }
    // As the others will look at it.
    Expected<void> is_good(const quic::TlsContext& client) const
    {
        for (const auto use: {quic::TlsContext::Use::SERVER, quic::TlsContext::Use::CLIENT}) {
            if (auto r = client.verify_own(use); !r) {
                return make_error(ErrorCode::INVALID_ARGUMENT, "the other servers would refuse the certificate {}: {}. It has to be of an authority in {}, and for "
                                                               "servers and for clients (extendedKeyUsage = serverAuth,clientAuth)",
                                  settings.certificate, r.error().message(), settings.authority);
            }
        }
        st::PeerIdentity who;
        who.names = client.own_identity()->names;
        if (!has_name(who, own_name)) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "the other servers would refuse the certificate {}: it is of {}, and this server, {}, has the name \"{}\"",
                              settings.certificate, names_of(who), settings.self, own_name);
        }
        return {};
    }
#endif
    // The files are read here, so not in the reactor's thread.
    Expected<void> take_certificates()
    {
#ifdef MEMORIA_LINKS_QUIC
        const std::lock_guard one(reads_files);
        Files fresh;
        if (settings.checks) {
            LOGOS_TRY_VOID(is_secret(settings.key));
        }
        quic::TlsServerConfig s;
        s.certificate = {settings.certificate, settings.key};
        s.client_ca_file = settings.authority;
        s.alpn = {std::string(rh::HRPC_QUIC_ALPN)};
        s.min_version = quic::TlsVersion::TLS_1_3;
        s.ticket_rotation = milliseconds(0);    // a resumed connection does not look at the certificate again
        LOGOS_TRY(fresh.as_server, quic::TlsContext::server(s));
        quic::TlsClientConfig c;
        c.certificate = s.certificate;
        c.ca_file = settings.authority;
        c.alpn = s.alpn;
        c.min_version = s.min_version;
        LOGOS_TRY(fresh.as_client, quic::TlsContext::client(c));
        if (settings.checks) {
            LOGOS_TRY_VOID(is_good(*fresh.as_client));
        }
        const auto is = fresh.as_client->own_identity();
        fresh.is = {is->not_before, is->not_after};
        // The port's secret is the same after a restart, so the others hear from it that their connections are gone.
        std::ifstream in(settings.key, std::ios::binary);
        std::string key((std::istreambuf_iterator<char>(in)), {});
        const std::string label = std::format("memoria links {} {}", settings.group, settings.self);
        uint8_t mac[32];
        size_t size = 0;
        const bool good = !key.empty() && EVP_Q_mac(nullptr, "HMAC", nullptr, "SHA256", nullptr, key.data(), key.size(),
                                                    reinterpret_cast<const unsigned char*>(label.data()), label.size(), mac, sizeof(mac), &size) && size == sizeof(mac);
        OPENSSL_cleanse(key.data(), key.size());
        if (!good) {
            return make_error(ErrorCode::IO, "{} can't be read again", settings.key);
        }
        fresh.secret.assign(reinterpret_cast<const char*>(mac), sizeof(mac));
        Expected<void> st{};
        const auto take_them = [&] {
            if (port) {
                st = port->set_tls(fresh.as_server);
                fresh.secret = files.secret;    // the port's till the next start, as the connections that are there know it
            }
            if (st) {
                const std::lock_guard guard(why_lock);
                files = std::move(fresh);
            }
        };
        runs ? there(take_them) : take_them();
        return st;
#else
        return make_error(ErrorCode::UNSUPPORTED, "this program was built without QUIC, which the certificates need");
#endif
    }
    static Expected<void> are_names(const std::map<uint64_t, Address>& servers)
    {
        std::map<std::string, uint64_t> all;
        for (const auto& [id, address]: servers) {
            const std::string& name = name_of(address);
            if (name.contains('*')) {
                return make_error(ErrorCode::INVALID_ARGUMENT, "the server {} has the name \"{}\": a pattern would be any server", id, name);
            }
            if (const auto [it, fresh] = all.emplace(lower(name), id); !fresh) {
                return make_error(ErrorCode::INVALID_ARGUMENT, "the servers {} and {} both have the name \"{}\", so a certificate would not tell them apart", it->second, id, name);
            }
        }
        return {};
    }
    // Whether this server could go by them.
    Expected<void> may_be(const std::map<uint64_t, Address>& servers) const;
    // Before the start, or in the reactor's thread.
    void set_servers(std::map<uint64_t, Address> servers, uint64_t highest)
    {
        std::vector<std::shared_ptr<Peer>> old, fresh;
        {
            const std::lock_guard guard(peers_lock);
            std::erase_if(peers, [&](const auto& x) {
                const auto it = servers.find(x.first);
                if (it != servers.end() && it->second == x.second->address) {
                    return false;
                }
                // It is to hear of that itself, if it is still where it was. The next connection goes to where it is then. One that is to have
                // another name in its certificate is none of us until it shows that (GL2).
                if (it != servers.end() && x.second->connected && (plain(settings) || name_of(it->second) == name_of(x.second->address))) {
                    x.second->address = it->second;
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
        settings.highest = highest;
        // Those that are none of us any more may have nothing to say, and are to hear of it: they come again, and are refused.
        std::vector<PoolSharedPtr<st::Session>> strangers;
        for (const auto& [at, from]: heard) {
            if (const auto s = sessions.find(at); s != sessions.end() && !settings.servers.contains(from)) strangers.push_back(s->second);
        }
        for (const auto& s: strangers) s->terminate("the server is not one of the group any more");
        for (const auto& p: old) {
            p->gone = true;
            if (p->session) {                   // that ends talk_once(), which may wait for one that takes nothing
                p->session->terminate("the server is not one of the group any more, or is elsewhere");
            }
            p->wakes.notify_all();
        }
        if (talks) {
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
                LOGOS_TRY(server, listens());
                fiber([this] { accept(); });
#ifdef MEMORIA_LINKS_QUIC
                if (!plain(settings)) {
                    fiber([this] { look_again(); });
                }
#endif
                for (const auto& [id, p]: peers) {
                    fiber([this, p] { talk(p); });
                }
                talks = true;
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
            talks = false;
#ifdef MEMORIA_LINKS_QUIC
            looks.notify_all();
#endif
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
#ifdef MEMORIA_LINKS_QUIC
            port.reset();
#endif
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
    const int files = !s.certificate.empty() + !s.key.empty() + !s.authority.empty();
    if (!files && !s.plain) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "without certificates the servers' connections are not protected: whoever reaches a port is believed. Settings::plain says that this is known");
    }
    if (files && (files < 3 || s.plain)) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "the certificate, its key and the authority go together, and not with Settings::plain");
    }
    if (!s.servers.contains(s.self) || s.group.empty() || !s.shards) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "the way to other servers needs the group's name, how many shards there are, and all addresses, this server's among them");
    }
    if (s.build.empty()) {
        s.build = build_of_this_program();
    }
    LOGOS_TRY_VOID(Impl::are_addresses(s.servers));
    if (s.listen.empty()) {
        s.listen = s.servers.at(s.self).host;
        if (!reactor::parse_ipv4(U8StringView(s.listen))) {
            if (!files) {
                return make_error(ErrorCode::INVALID_ARGUMENT, "this server's host, \"{}\", is a name, and without certificates whoever can reach its port is believed: "
                                                               "the address to listen at has to be said, 0.0.0.0 for all", s.listen);
            }
            s.listen = "0.0.0.0";
        }
    }
    else if (!reactor::parse_ipv4(U8StringView(s.listen))) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "the address to listen at, \"{}\", is no IPv4 address", s.listen);
    }
    auto impl = std::make_shared<Impl>(std::move(s));
    if (files) {
        LOGOS_TRY_VOID(Impl::are_names(impl->settings.servers));
        LOGOS_TRY_VOID(impl->take_certificates());
    }
    impl->set_servers(impl->settings.servers, impl->settings.highest);
    return std::shared_ptr<HrpcLinks>(new HrpcLinks(std::move(impl)));
}

Expected<void> HrpcLinks::is_host(std::string_view host)
{
    if (reactor::parse_ipv4(U8StringView(std::string(host)))) {
        return {};
    }
    const auto no = [&](std::string_view why) { return make_error(ErrorCode::INVALID_ARGUMENT, "\"{}\" is no IPv4 address and no name of a host{}", host, why); };
    if (host.contains(':')) {
        return no(": IPv6 is not built");
    }
    const auto digit = [](char c) { return c >= '0' && c <= '9'; };
    std::string_view rest = host, part;
    while (true) {
        part = rest.substr(0, rest.find('.'));
        const bool good = !part.empty() && part.size() <= 63 && part.front() != '-' && part.back() != '-' && std::ranges::all_of(part, [&](char c) {
            return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || digit(c) || c == '-' || c == '_';
        });
        if (!good || host.size() > 253) return no("");
        if (part.size() == rest.size()) break;
        rest.remove_prefix(part.size() + 1);
    }
    // What the C library takes for a number, 10.1 or 10.0.0.0x10, is not where one thinks it is.
    if (std::ranges::all_of(part, digit) || (part.size() > 1 && part[0] == '0' && (part[1] == 'x' || part[1] == 'X'))) return no("");
    return {};
}

Expected<void> HrpcLinks::start(Take take, Hear hear) { return impl_->start(std::move(take), std::move(hear)); }
void HrpcLinks::send(uint64_t shard, replication::Message message) { impl_->send(shard, std::move(message)); }
void HrpcLinks::tell(uint64_t to, uint64_t shard, std::vector<uint8_t> note) { impl_->tell(to, shard, std::move(note)); }
void HrpcLinks::stop() noexcept { impl_->stop(); }

Expected<void> HrpcLinks::Impl::may_be(const std::map<uint64_t, Address>& servers) const
{
    LOGOS_TRY_VOID(are_addresses(servers));
    if (!plain(settings)) {
        LOGOS_TRY_VOID(are_names(servers));
    }
    if (const auto it = servers.find(settings.self); it == servers.end() || it->second != own) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "the server {} is to be among the addresses, with its own one", settings.self);
    }
    return {};
}

Expected<void> HrpcLinks::set_servers(std::map<uint64_t, Address> servers, uint64_t highest)
{
    LOGOS_TRY_VOID(impl_->may_be(servers));
    const auto set = [&] { impl_->set_servers(std::move(servers), highest); };
    impl_->runs ? impl_->there(set) : set();
    return {};
}

Expected<void> HrpcLinks::set_servers_soon(std::map<uint64_t, Address> servers, uint64_t highest)
{
    LOGOS_TRY_VOID(impl_->may_be(servers));
    impl_->there_soon([impl = impl_, servers = std::move(servers), highest]() mutable { impl->set_servers(std::move(servers), highest); });
    return {};
}

HrpcLinks::Stats HrpcLinks::stats() const
{
    const std::lock_guard guard(impl_->why_lock);
    return {impl_->messages, impl_->batches, impl_->bytes, impl_->lost, impl_->came, impl_->refused, impl_->why, impl_->connections};
}

bool HrpcLinks::Certificate::ends_soon(std::chrono::system_clock::time_point now) const noexcept
{
    return until - now < std::min<std::chrono::system_clock::duration>(std::chrono::days(30), (until - from) / 3);
}

std::map<uint64_t, HrpcLinks::Certificate> HrpcLinks::certificates() const
{
    std::map<uint64_t, Certificate> all;
#ifdef MEMORIA_LINKS_QUIC
    if (plain(impl_->settings)) return all;
    {
        const std::lock_guard guard(impl_->why_lock);
        all.emplace(impl_->settings.self, impl_->files.is);
    }
    const std::shared_lock peers(impl_->peers_lock);
    for (const auto& [id, p]: impl_->peers) {
        const std::lock_guard guard(p->lock);
        if (p->connected && p->shows) all.emplace(id, *p->shows);
    }
#endif
    return all;
}

Expected<void> HrpcLinks::new_certificates()
{
    if (plain(impl_->settings)) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "these servers have no certificates, by Settings::plain");
    }
    return impl_->take_certificates();
}

bool HrpcLinks::connected(uint64_t server) const noexcept
{
    const auto p = impl_->peer(server);
    return p && p->connected;
}

}
