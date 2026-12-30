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

#include "served.hpp"

#include "places.hpp"
#include "server.hpp"

#include <memoria/hrpc/interface.hpp>
#include <memoria/reactor/hrpc/hrpc.hpp>
#ifdef MSQLD_HRPC_QUIC
#include <memoria/reactor/hrpc/quic.hpp>
#endif
#include <memoria/reactor/reactor.hpp>
#include <memoria/sql/binary_codec.hpp>
#include <memoria/sql/errors.hpp>
#include <memoria/sql/module_service.hpp>

#include <memoria/core/tools/sha256.hpp>

#include <algorithm>
#include <charconv>
#include <cstring>
#include <format>
#include <unordered_map>
#include <utility>

namespace memoria::msqld {

namespace st = hrpc::st;
namespace rh = reactor::hrpc;
using Clock = std::chrono::steady_clock;
using std::chrono::milliseconds;
using Digest = sql::ServicePeer::Digest;

namespace {

constexpr size_t Stack = 8u << 20;                     // a statement's (main.cpp)
constexpr milliseconds Late{100};
constexpr milliseconds Leave{1000};                     // for callers, when the server stops

// A session of the database that takes one call of a role after another.
struct Kept {
    sql::Database db;
    sql::Database::Settings first;                     // as a call finds it
    std::vector<std::pair<std::string, std::string>> given;     // ALTER ROLE's and ALTER DATABASE's settings in it
    int32_t pid{};                                     // its last call's
    std::string role;
    Clock::time_point last{Clock::now()};
    ~Kept()
    {
        first.end_session();
        if (db.settings().has_temp()) db.drop_session_store();
    }
};
using KeptP = std::unique_ptr<Kept>;

}

struct ModulePool {
    explicit ModulePool(const ServedSettings& s): places(s.calls, s.waiting) {}
    Places places;
    std::vector<KeptP> idle;                           // the last used one at the end; their session's closures know `places`
    bool closed{};
};

std::string HrpcAddress::shown() const { return std::format("{}://{}:{}", quic ? "quic" : "tcp", host, port); }

Expected<HrpcAddress> HrpcAddress::of(const std::string& text)
{
    HrpcAddress a;
    std::string_view rest = text;
    const auto bad = [&](std::string_view why) { return make_error(ErrorCode::INVALID_ARGUMENT, "--hrpc-listen {}: {}", text, why); };
    if (rest.starts_with("quic://")) a.quic = true;
    else if (!rest.starts_with("tcp://")) return bad("tcp://HOST:PORT or quic://HOST:PORT");
    rest.remove_prefix(a.quic ? 7 : 6);
    const size_t colon = rest.rfind(':');
    if (colon == rest.npos) return bad("it has no port (0: a free one)");
    const auto port = rest.substr(colon + 1);
    const auto [end, err] = std::from_chars(port.data(), port.data() + port.size(), a.port);
    if (err != std::errc{} || end != port.data() + port.size()) return bad("a port is a number from 0 to 65535");
    a.host = rest.substr(0, colon) == "localhost" ? "127.0.0.1" : std::string(rest.substr(0, colon));
    if (!reactor::parse_ipv4(U8StringView(a.host))) return bad("not an IPv4 address");
    return a;
}

// A session of HRPC, on the main thread. A login in a database is of it, and ends with it.
struct ServedModules::Impl {
    struct Login {
        std::weak_ptr<Hosted> at;
        fibers::mutex mutex;                           // who asks first asks for all
        bool there{};
        Server* server{};
        std::string db, role;                          // as they were counted
        ~Login() { if (there) server->release_login(db, role); }
    };
    using LoginP = std::shared_ptr<Login>;
    struct Peer {
        std::string address, name;                     // an IP address, and the CN of a checked certificate: empty if it has none, or several
        bool secure{}, certified{};
        bool known{};                                  // it has logged in once, or has a certificate
        int calls{};                                   // that run
        Clock::time_point came{Clock::now()};
        std::map<std::pair<const Hosted*, std::string>, LoginP> logins;
    };
    using PeerP = std::shared_ptr<Peer>;

    // What is to be done on a database's thread. Who asked waits on the main one, to its end, whatever happens.
    struct Ask {
        enum class What: uint8_t { login, describe, names, call } what{};
        std::shared_ptr<Hosted> at;
        PeerP by;
        std::string role;
        std::string interface;
        std::vector<uint8_t> actor, command;
        std::optional<Digest> digest;
        bool takes_rows{};

        // What came of it, before `done`.
        enum class End: uint8_t { good, denied, changed, nobody, failed, stopped } end{End::good};
        std::string why;
        std::vector<uint8_t> description;
        std::vector<std::string> names;
        sql::ModuleAnswer answer;

        bool done{};
        fibers::mutex mutex;
        fibers::condition_variable cv;

        void ends(End e, std::string text)
        {
            end = e;
            why = std::move(text);
        }

        // On any thread: nobody wants it any more.
        void give_up() noexcept
        {
            const std::lock_guard lk(guard);
            given_up = true;
            if (interrupt) interrupt->end();
        }
        bool is_given_up() noexcept
        {
            const std::lock_guard lk(guard);
            return given_up;
        }
        // Its session: from now on it can be interrupted, and till when. False: it has been given up.
        bool runs(std::shared_ptr<sql::Interrupt> i) noexcept
        {
            const std::lock_guard lk(guard);
            interrupt = std::move(i);
            return !given_up;
        }

    private:
        std::mutex guard;
        bool given_up{};
        std::shared_ptr<sql::Interrupt> interrupt;
    };
    using AskP = std::shared_ptr<Ask>;

    Impl(Server& server, ServedSettings s): server_(server), settings_(std::move(s)) {}

    // ---- The main thread: sessions of HRPC and their calls

    Expected<void> listen()
    {
        if (settings_.listen.empty()) return {};
        endpoints_ = st::EndpointRepository::make();
        endpoints_->set_default_handler([this](PoolSharedPtr<st::Context> ctx) -> Expected<hrpc::Response> {
            handlers_++;
            auto r = handle(ctx);
            if (--handlers_ == held_) moved_.notify_all();
            return r;
        });
        for (auto& a: settings_.listen) {
            LOGOS_TRY(const auto server, server_at(a));
            servers_.push_back(server);
            fibers::fiber(fibers::attributes{"msqld hrpc"}, [this, server, secure = a.quic] {
                while (auto s = server->new_session()) take(*s, secure);
            }).detach();
        }
        return {};
    }

    // A listening one; `a` gets its port.
    Expected<PoolSharedPtr<st::Server>> server_at(HrpcAddress& a) const
    {
        if (!a.quic) {
            LOGOS_TRY(auto s, rh::make_tcp_server(hrpc::TCPServerSocketConfig::of_host(U8StringView(a.host), a.port), endpoints_));
            LOGOS_TRY_VOID(s->listen());
            a.port = s->port();
            return PoolSharedPtr<st::Server>(s);
        }
#ifdef MSQLD_HRPC_QUIC
        http::TlsServerConfig c;
        c.certificate = {settings_.certificate, settings_.key};
        c.alpn = {std::string(rh::HRPC_QUIC_ALPN)};
        c.min_version = http::TlsVersion::TLS_1_3;
        c.client_ca_file = settings_.client_ca;
        rh::QuicServerConfig q;
        q.quic.address = *reactor::parse_ipv4(U8StringView(a.host));
        q.quic.port = a.port;
        LOGOS_TRY(q.quic.tls, http::TlsContext::server(c));
        LOGOS_TRY(auto s, rh::make_quic_server(std::move(q), endpoints_));
        LOGOS_TRY_VOID(s->listen());
        a.port = s->port();
        return PoolSharedPtr<st::Server>(s);
#else
        return make_error(ErrorCode::UNSUPPORTED, "this msqld was built without QUIC");
#endif
    }

    void take(const PoolSharedPtr<st::Session>& session, bool secure)
    {
        // As many as PostgreSQL's port takes, and counted apart from those.
        // One who has a role is not kept out by those who only hold connections: the oldest of these goes.
        st::Session* out = nullptr;
        if (peers_.size() >= size_t(server_.options_.max_connections)) {
            Clock::time_point first = Clock::time_point::max();
            for (const auto& [s, p]: peers_) {
                if (p->known || p->calls || p->came >= first) continue;
                first = p->came;
                out = s;
            }
            if (!out) return session->terminate("too many clients already");
        }
        auto peer = std::make_shared<Peer>();
        peer->secure = secure;
        if (const auto id = session->peer_identity()) {
            peer->certified = peer->known = true;
            peer->name = id->common_name;
        }
        // "tcp A.B.C.D:PORT", and after it what the transport knows besides.
        std::string at(session->peer());
        at.erase(0, at.find(' ') + 1);
        at.resize(std::min(at.size(), at.find(' ')));
        at.resize(std::min(at.size(), at.rfind(':')));
        peer->address = std::move(at);
        peers_[session.get()] = std::move(peer);
        fibers::fiber(fibers::attributes{"msqld hrpc session"}, [this, session] {
            (void)session->handle_messages();
            peers_.erase(session.get());
            if (peers_.empty()) moved_.notify_all();
        }).detach();
        if (out) out->terminate("too many clients already, and this one has not logged in");       // its fiber holds it
    }

    void drop_strangers()
    {
        const auto till = Clock::now() - settings_.login;
        std::vector<st::Session*> out;
        for (const auto& [s, p]: peers_) if (!p->known && !p->calls && p->came <= till) out.push_back(s);
        for (auto* s: out) if (peers_.contains(s)) s->terminate("nobody has logged in over this connection for too long");
    }

    using Code = hrpc::HrpcErrors;
    static Expected<hrpc::Response> refused(Code code, std::string_view why) { return hrpc::interface_refusal(code, why); }

    Expected<hrpc::Response> handle(const PoolSharedPtr<st::Context>& ctx)
    {
        const auto it = peers_.find(ctx->session().get());
        if (it == peers_.end() || stopping_) return refused(Code::REFUSED, "the server is shutting down");
        const PeerP peer = it->second;
        struct Runs {
            Peer& peer;
            explicit Runs(Peer& p): peer(p) { peer.calls++; }
            ~Runs() { peer.calls--; }
        } runs(*peer);
        const auto rq = ctx->request();
        auto by = hrpc::CallerInfo::of(rq);
        // Who calls: the certificate says it, or the call does.
        if (peer->certified) {
            if (peer->name.empty()) return refused(Code::DENIED, "the subject of the certificate has not one CN, which is the role");
            if (!by.user.empty() && by.user != peer->name) return refused(Code::DENIED, std::format("the certificate is of \"{}\", and the call says that it is of \"{}\"", peer->name, by.user));
            by.user = peer->name;
        }
        if (by.user.empty()) return refused(Code::DENIED, "the call does not say who makes it: in SQL, the option user of a user mapping does");
        if (by.user.size() > 200 || !sql::verify_utf8(by.user) || by.user.contains('\0')) return refused(Code::DENIED, "what the call says of who makes it is no name");

        LOGOS_TRY(auto command, hrpc::interface_command(rq));
        const auto endpoint = ctx->endpoint_id();
        if (endpoint == Describe) return tells(*ctx, peer, by.user, command);

        const auto ask = std::make_shared<Ask>();
        ask->what = Ask::What::call;
        ask->by = peer;
        ask->role = std::move(by.user);
        ask->command = std::move(command);
        ask->digest = by.digest;
        ask->takes_rows = ctx->output_channels() > 0;
        std::vector<uint8_t> bytes(32);
        std::memcpy(bytes.data(), &endpoint, 32);
        if (const auto mark = sql::actor_mark(bytes)) {
            ask->at = with_mark(*mark);
            ask->actor = std::move(bytes);
        }
        else if (auto e = find(endpoint)) {
            ask->at = std::move(e->first);
            ask->interface = std::move(e->second);
        }
        if (!ask->at) return refused(Code::INVALID_ENDPOINT, ask->actor.empty() ? "there is no such interface here" : "there is no such actor here");
        if (auto no = login(peer, ask->at, ask->role)) return refused(Code::DENIED, *no);
        // An actor is there whether somebody has a reference to it or not.
        if (!ask->actor.empty() && hrpc::released(ask->command)) {
            static const auto nothing = [] {
                auto doc = hrpc::detail::writ_must(logos::writ::compactify_root(logos::writ::AnyVal{}), "make nothing");
                return std::vector<uint8_t>(doc.blob_data(), doc.blob_data() + doc.blob_size());
            }();
            return hrpc::interface_response(nothing);
        }

        ctx->set_cancel_listener([a = std::weak_ptr(ask)] { if (const auto x = a.lock()) x->give_up(); });
        std::optional<Clock::time_point> until;
        // The caller knows first that its time is over, and cancels; this is for one that cannot.
        if (by.left) until = Clock::now() + std::clamp<milliseconds>(*by.left, milliseconds(0), std::chrono::hours(24 * 365)) + Late;
        run(ask, until);
        using End = Ask::End;
        switch (ask->end) {
            case End::good: break;
            case End::denied: return refused(Code::DENIED, ask->why);
            case End::changed: return refused(Code::CHANGED, "the interface has changed");
            case End::nobody:
                names_.erase(endpoint);
                return refused(Code::INVALID_ENDPOINT, ask->why);
            case End::failed: return refused(Code::OTHER, ask->why);
            case End::stopped:
                if (!ask->answer.partly) return refused(Code::REFUSED, "the server is shutting down");
                return never(*ctx);
        }
        const auto& rows = ask->answer.rows;
        for (size_t i = 0; i < rows.size(); i++) { LOGOS_TRY_VOID(hrpc::put_out(*ctx, 0, rows[i])); }
        return hrpc::interface_response(ask->answer.reply);
    }

    // A call that the stop has cut, and something of it stays: no answer is true, so that its connection has to break.
    Expected<hrpc::Response> never(st::Context& ctx)
    {
        held_++;
        moved_.notify_all();
        {
            std::unique_lock lk(mutex_);
            moved_.wait(lk, [&] { return cut_; });
        }
        ctx.session()->terminate("the server has stopped");
        held_--;
        return make_error(ErrorCode::CLOSED, "the server has stopped");
    }

    // `ask` done on its database's thread. Till `until`; then it is given up, and its end waited for.
    void run(const AskP& ask, std::optional<Clock::time_point> until = {})
    {
        asks_.insert(ask);
        if (stopping_) ask->give_up();
        const int here = reactor::engine().cpu();
        reactor::engine().run_at_async(ask->at->home, [this, ask, here] {
            fibers::fiber(fibers::attributes{"msqld module call", Stack}, [this, ask, here] {
                run_here(*ask);
                reactor::engine().run_at_async(here, [ask] {
                    ask->done = true;
                    ask->cv.notify_all();
                });
            }).detach();
        });
        {
            std::unique_lock lk(ask->mutex);
            const auto done = [&] { return ask->done; };
            if (until && !ask->cv.wait_until(lk, *until, done)) ask->give_up();
            ask->cv.wait(lk, done);
        }
        asks_.erase(ask);
    }

    // None: the role is logged in to the database, for as long as the session of HRPC lasts.
    std::optional<std::string> login(const PeerP& peer, const std::shared_ptr<Hosted>& at, const std::string& role)
    {
        auto& slot = peer->logins[{at.get(), role}];
        if (!slot || slot->at.lock() != at) {
            slot = std::make_shared<Login>();
            slot->at = at;
        }
        const LoginP l = slot;
        const std::lock_guard one(l->mutex);
        if (l->there) return std::nullopt;
        const auto ask = std::make_shared<Ask>();
        ask->what = Ask::What::login;
        ask->at = at;
        ask->by = peer;
        ask->role = role;
        run(ask);
        if (ask->end != Ask::End::good) {
            // Who tries one name after another leaves nothing here.
            if (const auto it = peer->logins.find({at.get(), role}); it != peer->logins.end() && it->second == l) peer->logins.erase(it);
            return std::move(ask->why);
        }
        l->server = &server_;
        l->db = std::move(ask->interface);
        l->role = role;
        l->there = true;
        peer->known = true;
        return std::nullopt;
    }

    // ---- logos.idl.Describe

    Expected<hrpc::Response> tells(st::Context& ctx, const PeerP& peer, const std::string& role, std::span<const uint8_t> command)
    {
        using Of = hrpc::DescribeQuestion::Of;
        LOGOS_TRY(const auto asked, hrpc::describe_question(command));
        const auto ask = std::make_shared<Ask>();
        ask->by = peer;
        ask->role = role;
        ctx.set_cancel_listener([a = std::weak_ptr(ask)] { if (const auto x = a.lock()) x->give_up(); });
        if (asked.of == Of::interfaces) {
            // Of those databases that the caller has a login for.
            std::vector<std::string> all;
            ask->what = Ask::What::names;
            for (const auto& h: server_.hosts()) {
                if (login(peer, h, role)) continue;
                ask->at = h;
                ask->done = false;
                run(ask);
                for (auto& n: ask->names) all.push_back(std::move(n));
                ask->names.clear();
            }
            LOGOS_TRY(const auto reply, hrpc::interfaces_are(all));
            return hrpc::interface_response(reply);
        }
        const auto is = [&](std::optional<std::span<const uint8_t>> bytes) -> Expected<hrpc::Response> {
            LOGOS_TRY(const auto reply, hrpc::described_as(bytes));
            return hrpc::interface_response(reply);
        };
        const auto id = hrpc::endpoint_id_of_name(asked.name);
        auto e = find(id);
        if (!e) return is(std::nullopt);
        if (auto no = login(peer, e->first, role)) return refused(Code::DENIED, *no);
        ask->what = Ask::What::describe;
        ask->at = std::move(e->first);
        ask->interface = asked.name;
        run(ask);
        switch (ask->end) {
            case Ask::End::good: break;
            case Ask::End::denied: return refused(Code::DENIED, ask->why);
            case Ask::End::nobody: names_.erase(id); return is(std::nullopt);
            case Ask::End::stopped: return refused(Code::REFUSED, "the server is shutting down");
            default: return refused(Code::OTHER, ask->why);
        }
        if (asked.of == Of::description) return is(ask->description);
        const auto digest = Sha256::hash(std::span<const uint8_t>(ask->description));
        return is(std::span<const uint8_t>(digest));
    }

    // ---- Whom an endpoint is

    using Found = std::pair<std::shared_ptr<Hosted>, std::string>;
    std::optional<Found> known(const hrpc::EndpointID& id) const
    {
        const auto it = names_.find(id);
        if (it == names_.end()) return std::nullopt;
        auto at = it->second.first.lock();
        if (!at || !server_.serves(*at)) return std::nullopt;
        return Found{std::move(at), it->second.second};
    }
    // A module that nobody has asked for yet may have been made a moment ago: then all databases are looked at.
    std::optional<Found> find(const hrpc::EndpointID& id)
    {
        if (auto r = known(id)) return r;
        const std::lock_guard one(looking_);
        if (auto r = known(id)) return r;
        decltype(names_) all;
        for (const auto& h: server_.hosts()) {
            const int32_t pid = server_.next_pid_++;
            if ((h->copy && !h->copy->usable()) || !server_.join(pid, *h)) continue;
            const auto names = reactor::engine().run_at(h->home, [&] { return sql::module_interfaces(h->db->session()); });
            server_.detach(pid, *h);
            for (const auto& n: names) all.emplace(hrpc::endpoint_id_of_name(n), std::pair(std::weak_ptr(h), n));
        }
        names_ = std::move(all);
        return known(id);
    }
    std::shared_ptr<Hosted> with_mark(uint64_t mark)
    {
        for (const auto& h: server_.hosts()) {
            const auto actors = server_.actors_of(h, false);
            if (actors && *actors && (*actors)->mark() == mark) return h;
        }
        return nullptr;
    }

    // ---- The end

    void stop()
    {
        if (stopping_.exchange(true)) return;
        for (const auto& a: std::vector(asks_.begin(), asks_.end())) a->give_up();
        // No more sessions, and in those that there are no more calls.
        std::vector<fibers::fiber> ends;
        for (const auto& s: servers_) ends.emplace_back(fibers::attributes{"msqld hrpc's end"}, [s] { (void)s->stop(std::chrono::hours(1)); });
        const auto end_all = [&] {
            for (const auto& [s, p]: std::map(peers_.begin(), peers_.end())) s->terminate("the server has stopped");
        };
        {
            std::unique_lock lk(mutex_);
            const auto answered = [&] { return handlers_ == held_; };
            // Rows that nobody reads would be waited for without end.
            if (!moved_.wait_for(lk, Leave, answered)) {
                lk.unlock();
                end_all();
                lk.lock();
                moved_.wait(lk, answered);
            }
            cut_ = true;
        }
        moved_.notify_all();
        // Those who do not go by themselves.
        {
            std::unique_lock lk(mutex_);
            (void)moved_.wait_for(lk, Leave, [&] { return peers_.empty(); });
        }
        end_all();
        for (auto& e: ends) (void)e.join();
    }

    // ---- A database's thread

    void run_here(Ask& a)
    {
        using What = Ask::What;
        using End = Ask::End;
        Hosted& h = *a.at;
        const int32_t mine = server_.next_pid_++;
        if ((h.copy && !h.copy->usable()) || !server_.join(mine, h)) return a.ends(End::nobody, "the database is not there any more");
        // For whoever cancels it, by this number or by a DROP DATABASE.
        struct Joined {
            Impl& i;
            Hosted& h;
            const int32_t pid;
            bool stays{};                              // its session does, idle
            ~Joined()
            {
                {
                    const std::lock_guard lk(i.pids_mutex_);
                    if (stays) i.pids_[pid].second = nullptr;
                    else i.pids_.erase(pid);
                }
                i.server_.detach(pid, h);
            }
        } joined{*this, h, mine};
        {
            const std::lock_guard lk(pids_mutex_);
            pids_[mine] = {a.at, &a};
        }
        if (a.what == What::login) return first_login(h, a);

        if (!h.modules) h.modules = std::make_shared<ModulePool>(settings_);
        const auto pool = h.modules;
        const auto left = [&] { return a.ends(End::stopped, "the call was given up"); };
        const bool counts = a.what == What::call;      // a question about what there is waits for no place: its asker gives it seconds
        if (counts && !pool->places.begin([&] { return a.is_given_up(); })) return left();
        struct Place {
            Places* of;
            ~Place() { if (of) of->end(); }
        } const place{counts ? &pool->places : nullptr};

        auto kept = session_for(h, *pool, a.role, mine);
        if (auto why = denied(h, a.role, kept->db)) return a.ends(End::denied, std::move(*why));
        if (a.runs(kept->db.interrupt())) work(a, kept->db);
        else left();
        const bool wanted = a.runs(nullptr);
        if (a.end == End::good && a.answer.cancelled && stopping_) a.end = End::stopped;
        // For the next one.
        if (wanted && !pool->closed && !stopping_ && kept->db.begin_anew(kept->first)) {
            kept->last = Clock::now();
            joined.stays = true;
            pool->idle.push_back(std::move(kept));
            if (pool->idle.size() > size_t(settings_.calls)) end(std::exchange(pool->idle.front(), {})), pool->idle.erase(pool->idle.begin());
        }
    }

    void work(Ask& a, sql::Database& db)
    {
        using End = Ask::End;
        // An error of the engine's here says that nothing was done.
        const auto fails = [&](const Error& e) {
            const auto state = sql::sqlstate(e);
            const bool nobody = state == "3F000" || (state == "02000" && !a.actor.empty());
            std::string why = sql::sql_message(e);
            if (const auto hint = sql::sql_hint(e); !hint.empty()) why += std::format(" ({})", hint);
            a.ends(state == "57014" && stopping_ ? End::stopped : nobody ? End::nobody : state == "42501" ? End::denied : End::failed, std::move(why));
        };
        switch (a.what) {
            case Ask::What::login: break;
            case Ask::What::names: a.names = sql::module_interfaces(db, true); break;
            case Ask::What::describe: {
                auto d = sql::describe_module(db, a.interface);
                if (d) a.description = std::move(*d);
                else fails(d.error());
                break;
            }
            case Ask::What::call: {
                auto r = sql::call_module(db, {a.interface, a.actor, a.digest, a.command, {}, a.takes_rows});
                if (!r) fails(r.error());
                else if (!*r) a.end = End::changed;
                else a.answer = std::move(**r);
                break;
            }
        }
    }

    KeptP session_for(Hosted& h, ModulePool& pool, const std::string& role, int32_t pid)
    {
        for (size_t i = pool.idle.size(); i-- > 0;) {
            if (pool.idle[i]->role != role) continue;
            auto r = std::move(pool.idle[i]);
            pool.idle.erase(pool.idle.begin() + ptrdiff_t(i));
            if (!r->db.refresh() || r->db.login_settings(role) != r->given) {
                end(std::move(r));
                continue;
            }
            {
                const std::lock_guard lk(pids_mutex_);
                pids_.erase(r->pid);
            }
            r->pid = pid;
            r->db.set_session(pid);
            return r;
        }
        auto k = KeptP(new Kept{h.db->session(), {}, {}, pid, role});
        k->db.set_session(k->pid);
        // As a session of PostgreSQL's port starts (Session::startup).
        k->given = k->db.login_settings(role);
        for (const auto& [n, v]: k->given) (void)k->db.set_startup(n, v);
        for (const auto& [n, v]: {std::pair<std::string_view, std::string_view>("session_authorization", role), {"application_name", "hrpc"}}) {
            // A role that has gone since its login: denied() says so.
            (void)k->db.set_startup(n, v);
        }
        k->db.set_waiting([&places = pool.places, left = false, interrupt = k->db.interrupt()](bool waits) mutable {
            if (waits) left = places.leave();
            else if (std::exchange(left, false)) places.come_back(*interrupt);
        });
        k->first = k->db.settings();
        return k;
    }
    void end(KeptP k)
    {
        const std::lock_guard lk(pids_mutex_);
        pids_.erase(k->pid);
    }

    // Why the role may not, now; none: it may. As Session::startup has it, and with its words.
    std::optional<std::string> denied(Hosted& h, const std::string& user, sql::Database& db)
    {
        const auto role = db.login_role(user);
        if (!role) {
            if (user == server_.superuser() || server_.options_.superuser_for_unknown) return std::nullopt;
            return std::format("role \"{}\" does not exist", user);
        }
        if (!role->login) return std::format("role \"{}\" is not permitted to log in", user);
        if (!db.login_database().allow) return std::format("database \"{}\" is not currently accepting connections", h.name);
        if (role->super) return std::nullopt;
        const auto may = db.may_connect(user);
        if (!may) return sql::sql_message(may.error());
        if (!*may) return std::format("permission denied for database \"{}\"", h.name);
        return std::nullopt;
    }

    void first_login(Hosted& h, Ask& a)
    {
        const auto no = [&](std::string why) { a.ends(Ask::End::denied, std::move(why)); };
        auto db = h.db->session();
        const auto role = db.login_role(a.role);
        const std::string name = h.name.empty() ? a.role : h.name;       // as PostgreSQL's port has it: a server of one database serves it by any name
        const Peer& by = *a.by;
        if (const auto hba = server_.hba()) {
            pgwire::HbaConnection c;
            c.ssl = by.secure;
            if (const auto ip = pgwire::parse_ip(by.address)) {
                c.family = ip->first;
                c.addr = ip->second;
            }
            c.user = a.role;
            c.database = name;
            c.member_of = [&](std::string_view of) { return db.role_member(a.role, of); };
            const auto* rule = pgwire::check_hba(*hba, c);
            const std::string where = std::format("host \"{}\", user \"{}\", database \"{}\", {}", by.address, a.role, name, by.secure ? "SSL encryption" : "no encryption");
            if (!rule) return no("no pg_hba.conf entry for " + where);
            if (rule->method == "reject") return no("pg_hba.conf rejects connection for " + where);
            // With a certificate its CN is the role: handle() has seen to it.
            if (rule->method == "cert" && !by.certified) return no("connection requires a valid client certificate");
            if (rule->method != "cert" && rule->method != "trust") return no(std::format("pg_hba.conf wants a password of the method {} for {}, and HRPC takes none: a line for it has the method cert or trust", rule->method, where));
        }
        else if (!by.certified && ((role && role->password) || !server_.options_.users.empty())) {
            return no(std::format("a password is wanted of \"{}\", and HRPC takes none: a certificate says who calls, or a line of pg_hba.conf has the method trust", a.role));
        }
        if (auto why = denied(h, a.role, db)) return no(std::move(*why));
        const bool limited = role && !role->super;
        const int full = server_.admit_login(name, a.role, limited ? int64_t(db.login_database().connlimit) : -1, limited ? int64_t(role->connlimit) : -1);
        if (full == 1) return no(std::format("too many connections for database \"{}\"", name));
        if (full == 2) return no(std::format("too many connections for role \"{}\"", a.role));
        a.interface = name;                            // what is counted
    }

    // ---- For the server

    void drop(Hosted& h, const std::function<bool(const Kept&)>& which)
    {
        if (!h.modules) return;
        auto& idle = h.modules->idle;
        for (size_t i = idle.size(); i-- > 0;) {
            if (!which(*idle[i])) continue;
            end(std::move(idle[i]));
            idle.erase(idle.begin() + ptrdiff_t(i));
        }
    }

    bool signal(int32_t pid, bool terminate)
    {
        std::shared_ptr<Hosted> at;
        {
            const std::lock_guard lk(pids_mutex_);
            const auto it = pids_.find(pid);
            if (it == pids_.end()) return false;
            if (it->second.second) it->second.second->give_up();
            else if (terminate) at = it->second.first.lock();
        }
        if (at) reactor::engine().run_at_v(at->home, [&] { drop(*at, [&](const Kept& k) { return k.pid == pid; }); });
        return true;
    }

    static inline const hrpc::EndpointID Describe = hrpc::endpoint_id_of_name(hrpc::DESCRIBE_INTERFACE);

    Server& server_;
    ServedSettings settings_;
    std::atomic<bool> stopping_{false};

    // The main thread's.
    PoolSharedPtr<st::EndpointRepository> endpoints_;
    std::vector<PoolSharedPtr<st::Server>> servers_;
    std::map<st::Session*, PeerP> peers_;
    std::unordered_map<hrpc::EndpointID, std::pair<std::weak_ptr<Hosted>, std::string>> names_;
    fibers::mutex looking_;
    std::set<AskP> asks_;
    size_t handlers_{}, held_{};                       // that run, and those of them that wait for the end
    bool cut_{};
    fibers::mutex mutex_;
    fibers::condition_variable moved_;

    // Any thread's: whose a process ID is, and what runs there.
    std::mutex pids_mutex_;
    std::map<int32_t, std::pair<std::weak_ptr<Hosted>, Ask*>> pids_;
};

ServedModules::ServedModules(Server& server, ServedSettings settings): impl_(std::make_unique<Impl>(server, std::move(settings))) {}
ServedModules::~ServedModules() = default;

Expected<void> ServedModules::listen() { return impl_->listen(); }
std::vector<HrpcAddress> ServedModules::addresses() const { return impl_->settings_.listen; }
void ServedModules::stop() { impl_->stop(); }
bool ServedModules::signal(int32_t pid, bool terminate) { return impl_->signal(pid, terminate); }

void ServedModules::drop_strangers() { impl_->drop_strangers(); }

void ServedModules::drop_idle(Hosted& h)
{
    const auto now = Clock::now();
    impl_->drop(h, [&](const Kept& k) { return now - k.last >= impl_->settings_.idle; });
    if (h.modules) for (const auto& k: h.modules->idle) k->db.drop_unused_plans();
}

void ServedModules::drop_all(Hosted& h)
{
    if (!h.modules) return;
    h.modules->closed = true;
    impl_->drop(h, [](const Kept&) { return true; });
}

}
