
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
#include "services.hpp"

#include <memoria/fibers/alarm.hpp>
#include <memoria/fibers/condition_variable.hpp>
#include <memoria/fibers/fiber.hpp>
#include <memoria/fibers/mutex.hpp>
#include <memoria/hrpc/interface.hpp>
#include <memoria/reactor/hrpc/http.hpp>
#ifdef MSQLD_HRPC_QUIC
#include <memoria/reactor/hrpc/quic.hpp>
#endif
#include <memoria/reactor/reactor.hpp>
#include <memoria/sql/statement_types.hpp>

#include <memoria/core/tools/sha256.hpp>

#include <algorithm>
#include <expected>
#include <format>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <utility>

#include <arpa/inet.h>
#include <netdb.h>
#include <sys/stat.h>

namespace memoria::msqld {

namespace {

namespace rh = reactor::hrpc;
namespace st = hrpc::st;
using Clock = std::chrono::steady_clock;
using std::chrono::milliseconds;
using sql::ServiceAddress;
using Kind = ServiceAddress::Kind;
using Bytes = sql::ServicePeer::Bytes;
using Digest = sql::ServicePeer::Digest;

constexpr milliseconds Look{20};            // how often cancels and deadlines are looked for

// What went wrong, in words.
template <class T>
using Said = std::expected<T, std::string>;

std::string said(const Error& e) { return std::string(to_string(e)); }

struct Key {
    Kind kind{};
    std::string host;
    uint16_t port{};
    std::string ca, certificate;
    auto operator<=>(const Key&) const = default;

    std::string shown() const
    {
        static constexpr std::array Names{"tcp", "h2c", "h2", "h3", "quic"};
        return std::format("{}://{}:{}", Names[size_t(kind)], host.contains(':') ? "[" + host + "]" : host, port);
    }
};

// A session, and what is known of the service at its other end.
struct Link {
    std::string at;
    std::shared_ptr<rh::HttpConnection> http;
    PoolSharedPtr<st::Session> session;
    std::map<std::string, Digest, std::less<>> has;    // SHA-256 of its interfaces' descriptions
    bool over{};
    std::string ended;                // why, if it was not in order
    size_t awaited{};                 // requests that have gone and that somebody waits for
    size_t used{};                    // those, and what is being asked besides
    Clock::time_point last{Clock::now()};
    std::optional<Clock::time_point> closing;
    bool distrusted{};                // it does not answer a cancel

    bool good() const { return !over && !distrusted && !closing && !session->is_closed() && !session->peer_draining(); }
    std::string why() const { return ended.empty() ? std::string("the connection was closed") : ended; }
};
using LinkP = std::shared_ptr<Link>;

struct Opening {
    fibers::mutex mutex;
    fibers::condition_variable done_cv;
    std::optional<Said<LinkP>> got;
};

enum class Bad : uint8_t { unavailable, failed, no_answer };
struct Failure {
    Bad bad;
    std::string what;
};

// A call, or a question for a description. Who waits for it may leave; it is then ended by who runs it.
struct Job {
    Key key;
    std::string interface;
    bool describes{};
    Digest digest{};
    std::optional<hrpc::Request> request;

    enum class At : uint8_t { before, sent, done } at{At::before};
    int tries{}, sent{};              // sessions asked for; how often it was sent and refused
    LinkP link;                       // where it was sent
    PoolSharedPtr<st::Call> call;
    bool answered{};                  // by the service, to a cancel too

    // What it came to, one of these; none of them: the service has another description.
    std::optional<hrpc::Response> response;
    std::optional<Bytes> description;
    std::optional<Failure> failure;

    // Who waits.
    const sql::Interrupt* interrupt{};
    Clock::time_point until{};
    bool left{}, over{};              // it has gone; it is told to
    fibers::mutex mutex;
    fibers::condition_variable cv;
};
using JobP = std::shared_ptr<Job>;

std::expected<reactor::IPAddress, std::string> resolved(const std::string& host)
{
    if (auto ip = reactor::parse_ipv4(U8StringView(host))) return *ip;
    if (host.contains(':')) return std::unexpected("IPv6 is not built yet");
    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* all = nullptr;
    if (const int rc = ::getaddrinfo(host.c_str(), nullptr, &hints, &all); rc != 0) return std::unexpected(std::format("the name \"{}\" is not known: {}", host, ::gai_strerror(rc)));
    char text[INET_ADDRSTRLEN]{};
    ::inet_ntop(AF_INET, &reinterpret_cast<const sockaddr_in*>(all->ai_addr)->sin_addr, text, sizeof(text));
    ::freeaddrinfo(all);
    auto ip = reactor::parse_ipv4(U8StringView(text));
    if (!ip) return std::unexpected(said(ip.error()));
    return *ip;
}

// A file of --service-keys: there, a file, and a key nobody else's.
Said<std::string> key_file(const std::string& dir, const std::string& name, bool secret)
{
    const std::string path = dir + "/" + name;
    struct stat s{};
    if (::stat(path.c_str(), &s) != 0) return std::unexpected(std::format("{} of --service-keys: {}", name, std::generic_category().message(errno)));
    if (!S_ISREG(s.st_mode)) return std::unexpected(std::format("{} of --service-keys is no file", name));
    // PostgreSQL's rule for a server's key.
    if (secret && (s.st_uid == 0 ? (s.st_mode & 027) : (s.st_mode & 077))) return std::unexpected(std::format("{} of --service-keys can be read by others: chmod 600", name));
    return path;
}

Said<std::shared_ptr<http::TlsContext>> tls_of(const std::string& keys, const Key& key, std::string_view alpn, http::TlsVersion least)
{
    http::TlsClientConfig c;
    c.alpn = {std::string(alpn)};
    c.min_version = least;
    if ((!key.ca.empty() || !key.certificate.empty()) && keys.empty()) return std::unexpected("its certificates are in the directory of msqld's --service-keys, which is not given");
    if (!key.ca.empty()) {
        auto f = key_file(keys, key.ca + ".crt", false);
        if (!f) return std::unexpected(std::move(f.error()));
        c.ca_file = *f;
    }
    if (!key.certificate.empty()) {
        auto chain = key_file(keys, key.certificate + ".crt", false), secret = key_file(keys, key.certificate + ".key", true);
        if (!chain) return std::unexpected(std::move(chain.error()));
        if (!secret) return std::unexpected(std::move(secret.error()));
        c.certificate = {*chain, *secret};
    }
    auto r = http::TlsContext::client(c);
    if (!r) return std::unexpected(said(r.error()));
    return *r;
}

milliseconds left_of(milliseconds limit, Clock::time_point began)
{
    return std::max(milliseconds(1), limit - std::chrono::duration_cast<milliseconds>(Clock::now() - began));
}

}

// All of it on one reactor thread: nothing here is locked against another one.
class ServiceThread {
public:
    explicit ServiceThread(const ServiceSettings& s): settings_(s) {}

    // The calling fiber waits: for its end, for `job`'s time, for a cancel.
    void wait(const JobP& job)
    {
        if (closed_ || (job->interrupt && job->interrupt->requested())) {
            job->failure = Failure{Bad::unavailable, "the call was given up before it was made"};
            return;
        }
        start([this, job] { run(job); });
        waiting_.insert(job.get());
        look();
        std::unique_lock lk(job->mutex);
        job->cv.wait(lk, [&] { return job->at == Job::At::done || job->over; });
        waiting_.erase(job.get());
        if (job->at == Job::At::done) return;
        job->left = true;
        const char* why = job->interrupt && job->interrupt->requested() ? "it was cancelled" : "the time is over";
        if (job->at == Job::At::before) {
            job->failure = Failure{Bad::unavailable, std::format("{} before the request could go to {}", why, job->key.shown())};
            return;
        }
        job->failure = Failure{Bad::no_answer, std::format("{}, and {} has not answered", why, job->key.shown())};
        forsake(*job->link);
        if (job->call) start([this, job] { cancel(job); });      // else run() does, when the request is out
    }

    void close()
    {
        closed_ = true;
        keep_.notify_all();
        links_.clear();
        for (const auto& l: std::vector(all_.begin(), all_.end())) l->session->terminate("msqld stops");
        std::unique_lock lk(mutex_);
        ended_.wait(lk, [&] { return fibers_ == 0; });      // one that is being opened has its time to the end
        none_.reset();
    }

private:
    template <class F>
    void start(F f)
    {
        fibers_++;
        fibers::fiber(fibers::attributes{"msqld service"}, [this, f = std::move(f)] {
            f();
            if (--fibers_ == 0) ended_.notify_all();
        }).detach();
    }

    // ---- Cancels and deadlines

    void look()
    {
        if (looks_) return;
        looks_ = true;
        start([this] {
            while (!waiting_.empty()) {
                fibers::this_fiber::sleep_for(Look);
                const auto now = Clock::now();
                for (auto* j: waiting_) {
                    if (j->over || (!(j->interrupt && j->interrupt->requested()) && now < j->until)) continue;
                    j->over = true;
                    j->cv.notify_all();
                }
            }
            looks_ = false;
        });
    }

    // ---- Sessions

    Said<LinkP> open(const Key& key)
    {
        if (closed_) return std::unexpected("msqld stops");
        if (const auto it = links_.find(key); it != links_.end()) {
            if (it->second->good()) return it->second;
            links_.erase(it);         // keep() ends it
        }
        auto& slot = openings_[key];
        if (!slot) {
            slot = std::make_shared<Opening>();
            start([this, key, o = slot] {
                auto got = connect(key);
                openings_.erase(key);
                if (got) links_[key] = *got;
                o->got = std::move(got);
                o->done_cv.notify_all();
            });
        }
        const auto mine = slot;
        std::unique_lock lk(mine->mutex);
        mine->done_cv.wait(lk, [&] { return mine->got.has_value(); });
        return *mine->got;
    }

    Said<LinkP> connect(const Key& key)
    {
        const auto began = Clock::now();
        const auto limit = settings_.opening;
        auto link = std::make_shared<Link>();
        link->at = key.shown();
        const bool secure = key.kind >= Kind::h2;
        if (!secure && (!key.ca.empty() || !key.certificate.empty())) return std::unexpected(std::format("{} has no certificates: h2, h3 and quic have", key.shown()));
#ifndef MSQLD_HRPC_QUIC
        if (key.kind == Kind::quic) return std::unexpected("this msqld was built without QUIC");
#endif
        // Both may wait for a disk or for a server of names; who has waited enough leaves the thread to it.
        struct Prepared {
            std::expected<reactor::IPAddress, std::string> ip{std::unexpect};
            std::shared_ptr<http::TlsContext> tls;
            bool done{};
            fibers::mutex mutex;
            fibers::condition_variable cv;
        };
        auto p = std::make_shared<Prepared>();
        fibers::fiber(fibers::attributes{"msqld service's name"}, [p, key, keys = settings_.keys, secure] {
            reactor::engine().run_in_thread_pool([&] {
                p->ip = resolved(key.host);
                if (!p->ip || !secure) return 0;
                const auto alpn = key.kind == Kind::h2 ? "h2" : key.kind == Kind::h3 ? "h3" : "hrpc/1";
                auto tls = tls_of(keys, key, alpn, key.kind == Kind::h2 ? http::TlsVersion::TLS_1_2 : http::TlsVersion::TLS_1_3);
                if (tls) p->tls = std::move(*tls);
                else p->ip = std::unexpected(std::move(tls.error()));
                return 0;
            });
            p->done = true;
            p->cv.notify_all();
        }).detach();
        {
            std::unique_lock lk(p->mutex);
            if (!p->cv.wait_for(lk, limit, [&] { return p->done; })) return std::unexpected(std::format("the name \"{}\" is not found in {} ms", key.host, limit.count()));
        }
        if (!p->ip) return std::unexpected(std::move(p->ip.error()));
        const auto ip = *p->ip;
        const bool named = !reactor::parse_ipv4(U8StringView(key.host));

        if (!none_) none_ = st::EndpointRepository::make();
        auto session = [&]() -> Expected<PoolSharedPtr<st::Session>> {
            switch (key.kind) {
                case Kind::tcp: {
                    auto c = hrpc::TCPClientSocketConfig::of_host(U8String(ip.to_string()), key.port);
                    c.set_connect_timeout(left_of(limit, began));
                    return rh::open_tcp_session(c, none_);
                }
                case Kind::h2c:
                case Kind::h2: {
                    http::Http2ClientConfig c;
                    c.tls = p->tls;
                    if (named) c.server_name = key.host;
                    c.authority = std::format("{}:{}", key.host, key.port);
                    c.connect_timeout = left_of(limit, began);
                    LOGOS_TRY(link->http, rh::HttpConnection::connect_h2(ip, key.port, std::move(c)));
                    const fibers::Alarm alarm(left_of(limit, began), [h = link->http.get()] { h->h2()->stream().abort(); });
                    return rh::open_http_session(link->http, none_);
                }
                case Kind::h3: {
                    http::Http3ClientConfig c;
                    c.tls = p->tls;
                    if (named) c.server_name = key.host;
                    c.authority = std::format("{}:{}", key.host, key.port);
                    c.handshake_timeout = left_of(limit, began);
                    LOGOS_TRY(link->http, rh::HttpConnection::connect_h3(ip, key.port, std::move(c)));
                    const fibers::Alarm alarm(left_of(limit, began), [h = link->http.get()] { (void)h->close(); });
                    return rh::open_http_session(link->http, none_);
                }
                case Kind::quic: break;
            }
#ifdef MSQLD_HRPC_QUIC
            rh::QuicClientOptions c;
            c.address = ip;
            c.port = key.port;
            c.quic.tls = p->tls;
            if (named) c.quic.server_name = key.host;
            c.quic.handshake_timeout = left_of(limit, began);
            c.quic.wait_confirmed = !key.certificate.empty();       // whether the service takes it
            return rh::open_quic_session(std::move(c), none_);
#else
            return make_error(ErrorCode::UNSUPPORTED, "no QUIC");
#endif
        }();
        if (!session) return std::unexpected(said(session.error()));
        link->session = std::move(*session);
        all_.insert(link);
        start([this, link] {
            auto r = link->session->handle_messages();
            if (!r) link->ended = said(r.error());
            link->over = true;
            if (link->http) (void)link->http->close();
            all_.erase(link);
        });
        if (closed_) link->session->terminate("msqld stops");
        else keep();
        Expected<void> ready;
        {
            const fibers::Alarm alarm(left_of(limit, began), [&] { link->session->terminate(std::format("no session in {} ms", limit.count())); });
            ready = link->session->ready();
            if (!ready && alarm.rung()) return std::unexpected(std::format("it accepts a connection and says nothing in {} ms", limit.count()));
        }
        if (!ready) {
            for (int i = 0; i < 100 && !link->over; i++) fibers::this_fiber::sleep_for(milliseconds(1));     // the loop knows why
            return std::unexpected(link->ended.empty() ? said(ready.error()) : link->ended);
        }
        return link;
    }

    // Sessions that nobody uses any more, or that get no new call, are closed; and cut, if that does not end them.
    void keep()
    {
        if (keeps_) return;
        keeps_ = true;
        start([this] {
            std::unique_lock lk(mutex_);
            while (!closed_ && !all_.empty()) {
                keep_.wait_for(lk, std::clamp(settings_.idle / 4, milliseconds(10), milliseconds(1000)));
                const auto now = Clock::now();
                std::erase_if(links_, [](const auto& x) { return !x.second->good(); });
                std::vector<LinkP> cut;
                for (const auto& l: std::vector(all_.begin(), all_.end())) {
                    if (l->closing) {
                        if (now - *l->closing >= settings_.cancelled) cut.push_back(l);
                    }
                    else if (l->used == 0 && (!l->good() || now - l->last >= settings_.idle)) {
                        l->closing = now;
                        start([l] { (void)l->session->close(); });
                    }
                }
                for (const auto& l: cut) l->session->terminate("it does not end");
            }
            keeps_ = false;
        });
    }

    // Nobody waits for one of its answers any more.
    void forsake(Link& l)
    {
        l.awaited--;
        cut(l);
    }
    static void cut(Link& l)
    {
        if (l.distrusted && l.awaited == 0 && !l.over) l.session->terminate("the service does not answer a cancel");
    }

    struct Use {
        Link& l;
        explicit Use(Link& x): l(x) { l.used++; }
        ~Use()
        {
            l.used--;
            l.last = Clock::now();
        }
    };

    // ---- Descriptions

    // An answer to a question of ours; what it is not, in words. `gone`: another session may answer.
    struct NoAnswer {
        std::string why;
        bool gone{}, refused{};
    };
    std::expected<std::optional<Bytes>, NoAnswer> ask(const LinkP& link, std::span<const uint8_t> command)
    {
        struct Got {
            fibers::mutex mutex;
            fibers::condition_variable cv;
            std::optional<Expected<hrpc::Response>> response;
        };
        auto got = std::make_shared<Got>();
        const Use use(*link);
        auto rq = hrpc::interface_request(command);
        if (!rq) return std::unexpected(NoAnswer{said(rq.error())});
        bool late = false;
        auto call = link->session->call(hrpc::endpoint_id_of_name(hrpc::DESCRIBE_INTERFACE), *rq, Optional<hrpc::ShardID>{}, [got](Expected<hrpc::Response> r) {
            got->response = std::move(r);
            got->cv.notify_all();
        });
        if (!call) return std::unexpected(NoAnswer{link->over ? link->why() : said(call.error()), true});
        {
            std::unique_lock lk(got->mutex);
            late = !got->cv.wait_for(lk, settings_.opening, [&] { return got->response.has_value(); });
        }
        if (late) {
            link->distrusted = true;
            cut(*link);
            return std::unexpected(NoAnswer{std::format("it does not say in {} ms what it has", settings_.opening.count())});
        }
        auto& r = *got->response;
        if (!r) return std::unexpected(NoAnswer{said(r.error()), true});
        if (r->status_code() != hrpc::StatusCode::OK) return std::unexpected(NoAnswer{r->error().description(), false, true});
        auto reply = hrpc::interface_reply(*r);
        if (!reply) return std::unexpected(NoAnswer{said(reply.error())});
        auto d = hrpc::described(*reply);
        if (!d) return std::unexpected(NoAnswer{said(d.error())});
        return std::move(*d);
    }

    std::expected<Bytes, NoAnswer> describe(const LinkP& link, const std::string& interface)
    {
        auto d = ask(link, hrpc::describe_command(interface));
        if (!d) {
            if (d.error().refused) d.error().why = std::format("it does not say what it has ({}: {})", hrpc::DESCRIBE_INTERFACE, d.error().why);
            return std::unexpected(std::move(d.error()));
        }
        if (!*d) return std::unexpected(NoAnswer{std::format("it has no interface \"{}\"", interface)});
        link->has[interface] = Sha256::hash(std::span<const uint8_t>(**d));
        return std::move(**d);
    }

    // The digest of the description that it has now; `kept`: what the caller knows.
    std::expected<Digest, NoAnswer> digest(const LinkP& link, const std::string& interface, const Digest& kept)
    {
        if (const auto it = link->has.find(interface); it != link->has.end()) return it->second;
        auto d = ask(link, hrpc::digest_command(interface));
        if (!d && d.error().gone) return std::unexpected(std::move(d.error()));
        if (!d && !d.error().refused) return std::unexpected(std::move(d.error()));
        if (d && *d && std::ranges::equal(**d, kept)) return link->has[interface] = kept;
        // Another one, or it has no digests: the description says.
        auto all = describe(link, interface);
        if (!all) return std::unexpected(std::move(all.error()));
        return link->has[interface];
    }

    // ---- A call

    static void end(const JobP& job)
    {
        if (job->left) return;
        job->at = Job::At::done;
        job->cv.notify_all();
    }
    static void fail(const JobP& job, Bad bad, std::string what)
    {
        if (job->left) return;
        job->failure = Failure{bad, std::move(what)};
        end(job);
    }

    void run(const JobP& job)
    {
        const auto cannot = [&](std::string_view why) { fail(job, Bad::unavailable, std::format("{} cannot be called: {}", job->key.shown(), why)); };
        std::string why = "it closes each connection";
        while (job->tries++ < 2) {
            auto opened = open(job->key);
            if (job->left) return;
            if (!opened) return cannot(opened.error());
            const auto link = *opened;
            const Use use(*link);
            if (job->describes) {
                auto d = describe(link, job->interface);
                if (job->left) return;
                if (!d) {
                    why = d.error().why;
                    if (d.error().gone) continue;
                    return cannot(why);
                }
                job->description = std::move(*d);
                return end(job);
            }
            const auto has = digest(link, job->interface, job->digest);
            if (job->left) return;
            if (!has) {
                why = has.error().why;
                if (has.error().gone) continue;
                return cannot(why);
            }
            if (*has != job->digest) return end(job);
            if (send(job, link, why)) return;
        }
        cannot(why);
    }

    // False: it has not gone, and another session may take it.
    bool send(const JobP& job, const LinkP& link, std::string& why)
    {
        const int sent = job->sent;
        auto call = link->session->call(hrpc::endpoint_id_of_name(job->interface), *job->request, Optional<hrpc::ShardID>{},
            [this, job](Expected<hrpc::Response> r) { answered(job, std::move(r)); },
            [&] {
                if (job->left) return false;
                job->at = Job::At::sent;
                job->link = link;
                link->awaited++;
                link->used++;
                return true;
            });
        if (call) {
            if (job->answered || job->sent != sent) return true;      // by now
            job->call = std::move(*call);
            if (job->left) cancel(job);
            return true;
        }
        if (job->at == Job::At::before) {
            why = link->over ? link->why() : said(call.error());
            return job->left;
        }
        if (!job->left) link->awaited--;
        release(*link);
        cut(*link);
        job->answered = true;
        fail(job, Bad::no_answer, std::format("the connection to {} broke while the request was sent: {}", link->at, said(call.error())));
        return true;
    }

    static void release(Link& l)
    {
        l.used--;
        l.last = Clock::now();
    }

    // In a fiber of its own.
    void answered(const JobP& job, Expected<hrpc::Response> r)
    {
        auto& link = *job->link;
        job->answered = true;
        job->call.reset();
        release(link);
        if (job->left) {
            job->cv.notify_all();     // cancel() waits for it
            return;
        }
        link.awaited--;
        cut(link);
        if (!r) {
            if (error_code(r.error()) == ErrorCode::REFUSED) {
                // It closes, and has not run this one: once more, over a new session.
                if (job->tries >= 2) return fail(job, Bad::unavailable, std::format("{} cannot be called: {}", link.at, said(r.error())));
                job->at = Job::At::before;
                job->answered = false;
                job->sent++;
                return start([this, job] { run(job); });
            }
            const bool ended = error_code(r.error()) == ErrorCode::CLOSED;
            return fail(job, Bad::no_answer, std::format("{} has not answered: {}", link.at, ended && !link.ended.empty() ? link.ended : said(r.error())));
        }
        if (r->status_code() == hrpc::StatusCode::OK) {
            job->response = std::move(*r);
            return end(job);
        }
        const auto e = r->error();
        if (e.type() == hrpc::ErrorType::HRPC) {
            const auto code = e.get(hrpc::HrpcError::CODE);
            const auto n = code ? code->as_i64().value_or(-1) : -1;
            if (n == int64_t(hrpc::HrpcErrors::INVALID_ENDPOINT)) return fail(job, Bad::unavailable, std::format("{} has no object with the interface \"{}\"", link.at, job->interface));
            if (n == int64_t(hrpc::HrpcErrors::LIMIT)) return fail(job, Bad::unavailable, std::format("{} does not take this call: {}", link.at, e.description()));
        }
        fail(job, Bad::failed, e.description().empty() ? std::string("the service failed and does not say why") : e.description());
    }

    // Who waited for it has left; its request has gone.
    void cancel(const JobP& job)
    {
        if (job->answered) return;
        const auto link = job->link;
        if (const auto call = job->call) (void)call->cancel();
        std::unique_lock lk(job->mutex);
        if (job->cv.wait_for(lk, settings_.cancelled, [&] { return job->answered || closed_; })) return;
        link->distrusted = true;
        cut(*link);
    }

    const ServiceSettings& settings_;
    bool closed_{}, looks_{}, keeps_{};
    std::map<Key, LinkP> links_;                  // those that take calls
    std::set<LinkP> all_;                         // and all that have not ended
    std::map<Key, std::shared_ptr<Opening>> openings_;
    std::set<Job*> waiting_;
    PoolSharedPtr<st::EndpointRepository> none_;  // a service calls nothing of ours
    size_t fibers_{};
    fibers::mutex mutex_;
    fibers::condition_variable ended_, keep_;
};

namespace {

class HrpcPeer: public sql::ServicePeer {
public:
    HrpcPeer(ServiceThread& at, const sql::ServiceTarget& to):
        at_(at), key_{to.address.kind, to.address.host, to.address.port, to.ca, to.certificate}, timeout_(to.timeout) {}

    Expected<Bytes> describe(std::string_view interface, const sql::ServiceCaller& by) override
    {
        const auto job = make(interface, by);
        job->describes = true;
        at_.wait(job);
        if (job->failure) return Unexpected(sql::service_unavailable(std::move(job->failure->what)));
        return std::move(*job->description);
    }

    Expected<std::optional<Bytes>> call(std::string_view interface, const Digest& digest, std::span<const uint8_t> command, const sql::ServiceCaller& by) override
    {
        const auto job = make(interface, by);
        job->digest = digest;
        LOGOS_TRY(job->request, hrpc::interface_request(command, {by.action, std::chrono::duration_cast<milliseconds>(job->until - Clock::now())}));
        at_.wait(job);
        if (job->failure) {
            auto& what = job->failure->what;
            switch (job->failure->bad) {
                case Bad::unavailable: return sql::service_unavailable(std::move(what));
                case Bad::failed:      return sql::service_failed(std::move(what));
                case Bad::no_answer:   return sql::service_no_answer(std::move(what));
            }
        }
        if (!job->response) return std::optional<Bytes>();
        LOGOS_TRY(auto reply, hrpc::interface_reply(*job->response));     // here: a reply is as deep as the service likes, and this stack is large
        return std::optional(std::move(reply));
    }

private:
    JobP make(std::string_view interface, const sql::ServiceCaller& by) const
    {
        auto job = std::make_shared<Job>();
        job->key = key_;
        job->interface = std::string(interface);
        job->interrupt = by.interrupt;
        job->until = std::min(by.until, Clock::now() + timeout_);
        return job;
    }

    ServiceThread& at_;
    Key key_;
    milliseconds timeout_;
};

}

Services::Services(ServiceSettings settings, int threads): settings_(std::move(settings))
{
    for (int i = 0; i < threads; i++) threads_.push_back(std::make_unique<ServiceThread>(settings_));
}

Services::~Services() = default;

sql::ServicePeers Services::peers()
{
    return [this](const sql::ServiceTarget& to) -> Expected<std::shared_ptr<sql::ServicePeer>> {
        return std::make_shared<HrpcPeer>(*threads_[size_t(reactor::engine().cpu())], to);
    };
}

void Services::close_here() { threads_[size_t(reactor::engine().cpu())]->close(); }

}
