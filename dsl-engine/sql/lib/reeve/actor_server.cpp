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

#include "actor_server.hpp"
#include "rules.hpp"

#include "actor_body.hpp"
#include "reeve.hpp"
#include "services.hpp"
#include "vm.hpp"

#include <memoria/core/tools/sha256.hpp>
#include <memoria/fibers/condition_variable.hpp>
#include <memoria/fibers/fiber.hpp>
#include <memoria/fibers/mutex.hpp>
#include <memoria/fibers/scheduler.hpp>
#include <memoria/sql/datetime.hpp>
#include <memoria/sql/errors.hpp>
#include <memoria/store/device/block_device.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <format>
#include <future>
#include <latch>
#include <limits>
#include <map>
#include <mutex>
#include <random>
#include <set>
#include <thread>

#include <fcntl.h>
#include <unistd.h>

namespace memoria::sql {

// ---- A try of an action

class ActorHost::Action {
public:
    uint64_t actor{};                 // its number
    std::string type;                 // "module.actor@version"
    uint64_t shard{}, number{};       // among what went out
    reeve::TryMessage what;
    std::mutex lock;
    bool cancelled{};
    bool withdrawn{};                 // by its actor
    std::shared_ptr<Interrupt> runs;  // while it does
};

namespace reeve {

namespace fs = std::filesystem;
using circuit::PackReader;
using circuit::PackWriter;

namespace {

constexpr const char* SHARDS = "shards.data";
constexpr const char* KEY = "key";
constexpr size_t KeyBytes = 32;
constexpr int64_t Epoch = UNIX_EPOCH_DAYS * USECS_PER_DAY;

int64_t time_of(int64_t ms) noexcept { return ms * 1000 + Epoch; }                       // a timestamptz
// Not before it; nothing: `infinity`, which does not come.
std::optional<int64_t> ms_of(int64_t t) noexcept
{
    if (t == std::numeric_limits<int64_t>::max()) return std::nullopt;
    int64_t since;
    if (__builtin_sub_overflow(t, Epoch - 999, &since)) since = t < 0 ? std::numeric_limits<int64_t>::min() : std::numeric_limits<int64_t>::max();
    return since / 1000;
}
int64_t clock_now() { return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count(); }

Unexpected nobody() { return fail("02000", "there is no such actor", "an actor's identifier is what `new` gave"); }
Unexpected stopped() { return fail("57P01", "the actors of this database have been stopped"); }

// Of a program, and not of the server.
bool spends(const Error& e) { return has_sqlstate(e) && sqlstate(e) != "57014" && !sqlstate(e).starts_with("XX"); }

ReplyMessage error_reply(uint64_t call, const Error& e)
{
    ReplyMessage r;
    r.call = call;
    r.state = has_sqlstate(e) ? std::string(sqlstate(e)) : "XX000";
    r.what = sql_message(e);
    r.detail = sql_detail(e);
    r.hint = sql_hint(e);
    return r;
}

// ---- Files

Unexpected file_error(const fs::path& p, const char* what)
{
    return make_error(ErrorCode::IO, "{}: {}: {}", p.string(), what, std::generic_category().message(errno));
}
Expected<std::string> read_file(const fs::path& p)
{
    const int fd = ::open(p.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return file_error(p, "open");
    std::string all;
    char buf[1 << 14];
    for (;;) {
        const auto n = ::read(fd, buf, sizeof buf);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) {
            auto e = file_error(p, "read");
            ::close(fd);
            return e;
        }
        if (n == 0) break;
        all.append(buf, size_t(n));
    }
    ::close(fd);
    return all;
}
// All of it is there, or nothing.
Expected<void> write_file(const fs::path& p, std::string_view bytes)
{
    static std::atomic<uint64_t> last{};
    const fs::path tmp = p.string() + std::format(".{}.{}.tmp", ::getpid(), ++last);
    const int fd = ::open(tmp.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
    if (fd < 0) return file_error(tmp, "open");
    auto done = [&]() -> Expected<void> {
        for (size_t at = 0; at < bytes.size();) {
            const auto n = ::write(fd, bytes.data() + at, bytes.size() - at);
            if (n < 0 && errno == EINTR) continue;
            if (n < 0) return file_error(tmp, "write");
            at += size_t(n);
        }
        if (::fsync(fd) != 0) return file_error(tmp, "fsync");
        return {};
    }();
    ::close(fd);
    if (done && ::rename(tmp.c_str(), p.c_str()) != 0) done = file_error(p, "rename");
    if (!done) {
        ::unlink(tmp.c_str());
        return done;
    }
    return store::flush_directory(p.parent_path());
}
Expected<void> rename_file(const fs::path& from, const fs::path& to)
{
    if (::rename(from.c_str(), to.c_str()) != 0) return file_error(to, "rename");
    return store::flush_directory(to.parent_path());
}

std::string hex(std::span<const uint8_t> bytes)
{
    std::string r;
    for (const auto b: bytes) r += std::format("{:02x}", b);
    return r;
}

// Of a file whose damage would not be seen.
std::string seal_of(std::string_view bytes)
{
    const auto h = Sha256::hash(std::span(reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size()));
    return std::string(reinterpret_cast<const char*>(h.data()), 8);
}

std::string version_of(const Texts& t)
{
    PackWriter to;
    for (const auto& [name, text]: t.all) {
        to.text(name);
        to.text(text);
    }
    const auto h = Sha256::hash(std::span<const uint8_t>(to.out));
    return hex(std::span(h).first(16));
}

// HMAC (RFC 2104) with a key of 32 bytes: who has not the key cannot tell it from chance.
std::array<uint8_t, 32> keyed_hash(std::string_view key, std::string_view text)
{
    std::string in(64, '\x36'), out(64, '\x5c');
    for (size_t i = 0; i < key.size(); i++) {
        in[i] = char(in[i] ^ key[i]);
        out[i] = char(out[i] ^ key[i]);
    }
    in += text;
    const auto first = Sha256::hash(in);
    out.append(reinterpret_cast<const char*>(first.data()), first.size());
    const auto h = Sha256::hash(out);
    std::array<uint8_t, 32> r{};
    std::ranges::copy(h, r.begin());
    return r;
}

// ---- Waiting for another thread

// It is told once, from any thread; one fiber waits.
class Told {
public:
    void tell()
    {
        fibers::FiberContext* who;
        {
            const std::lock_guard guard(lock_);
            if (told_) return;
            told_ = true;
            who = who_;
        }
        if (who) fibers::Scheduler::wake(who);
    }
    void wait()
    {
        auto& scheduler = fibers::Scheduler::current();
        {
            const std::lock_guard guard(lock_);
            if (told_) return;
            who_ = scheduler.running();
        }
        scheduler.suspend("an actor");
    }

private:
    std::mutex lock_;
    bool told_{};
    fibers::FiberContext* who_{};
};

// Also told when the statement is to end. Nobody else can: a fiber is woken once, and not by its deadline too.
Expected<void> wait_for(Ctx& ctx, Told& told)
{
    {
        StackSuspend suspend;
        fibers::mutex lock;
        fibers::condition_variable over;
        bool done = false;
        fibers::fiber looks([&] {
            std::unique_lock guard(lock);
            while (!over.wait_for(guard, std::chrono::milliseconds(20), [&] { return done; })) {
                if ((ctx.interrupt && ctx.interrupt->requested()) || std::chrono::steady_clock::now() >= ctx.deadline) {
                    told.tell();
                    return;
                }
            }
        });
        told.wait();
        {
            std::unique_lock guard(lock);
            done = true;
            over.notify_all();
        }
        (void)looks.join();
    }
    return ctx.poll_interrupt();
}

// What another thread says, for one that waits in a statement.
template <class T>
struct Answer {
    Told told;
    std::mutex lock;
    std::optional<Expected<T>> value;

    void set(Expected<T> v)
    {
        {
            const std::lock_guard guard(lock);
            if (value) return;
            value = std::move(v);
        }
        told.tell();
    }
};
template <class T>
Expected<T> wait_for(Ctx& ctx, const std::shared_ptr<Answer<T>>& a)
{
    LOGOS_TRY_VOID(wait_for(ctx, a->told));
    const std::lock_guard guard(a->lock);
    if (!a->value) return stopped();
    return std::move(*a->value);
}

// Whatever happens to the statement.
template <class T>
Expected<T> wait_out(const std::shared_ptr<Answer<T>>& a)
{
    {
        StackSuspend suspend;
        a->told.wait();
    }
    const std::lock_guard guard(a->lock);
    return std::move(*a->value);
}

// ---- What a thread makes of a type

struct TypeName {
    std::string module, actor, version;
    static std::optional<TypeName> of(std::string_view s)
    {
        const size_t v = s.rfind('@'), a = v == std::string_view::npos ? v : s.rfind('.', v);
        if (a == std::string_view::npos) return std::nullopt;
        return TypeName{std::string(s.substr(0, a)), std::string(s.substr(a + 1, v - a - 1)), std::string(s.substr(v + 1))};
    }
};

using Programs = SessionState::Given;
Expected<std::shared_ptr<const Programs>> programs_in(const fs::path& file)
{
    LOGOS_TRY(const auto bytes, read_file(file));
    PackReader from({reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size()});
    Texts texts;
    for (size_t n = from.count(); n > 0 && from.ok; n--) {
        std::string name(from.text());
        texts.all.emplace_back(std::move(name), std::string(from.text()));
    }
    // A text with other bytes may be a program too.
    if (!from.ok || from.more() || version_of(texts) != file.filename()) return make_error(ErrorCode::CORRUPT_DATA, "{} is damaged", file.string());
    auto all = std::make_shared<Programs>();
    std::map<std::string, LibraryTexts, std::less<>> library;
    for (const auto& [name, text]: texts.all) {
        if (const size_t of = name.find('/'); of != name.npos) library[name.substr(0, of)].emplace(name.substr(of + 1), text);
    }
    for (const auto& [name, text]: texts.all) {
        if (name.contains('/')) continue;
        const DatalogLibrary its = library_of(library[name]);
        auto parsed = parse_module(text, &its);
        if (!parsed.module) return make_error(ErrorCode::CORRUPT_DATA, "{}: the module `{}` is not one", file.string(), name);
        all->emplace(name, compile(parsed.module, text));
    }
    return all;
}
Expected<std::pair<std::shared_ptr<const Program>, int>> actor_in(const Programs& all, const TypeName& t)
{
    const auto p = all.find(t.module);
    if (p != all.end()) {
        const auto& actors = p->second->module->actors;
        const auto a = std::ranges::find(actors, t.actor, &Actor::name);
        if (a != actors.end()) return std::pair(p->second, int(a - actors.begin()));
    }
    return make_error(ErrorCode::CORRUPT_DATA, "the version {} of `{}` has no actor `{}`", t.version, t.module, t.actor);
}

// The modules that a session has for a while, in place of its catalog's; null: the catalog's.
class Modules {
public:
    Modules(SessionState& st, std::shared_ptr<const Programs> now): st_(st), was_(std::exchange(st.given, std::move(now))) {}
    ~Modules() { st_.given = std::move(was_); }
    Modules(const Modules&) = delete;

private:
    SessionState& st_;
    std::shared_ptr<const Programs> was_;
};

// One thread's, for one host.
struct Workshop {
    std::unique_ptr<Bench> room;      // a session to make kinds in
    // By types. A bench takes 1.6 MB; of those that no actor in memory is on, the last few stay: theirs may only sleep.
    struct Kept {
        std::shared_ptr<ActorBench> bench;
        uint64_t used;
    };
    static constexpr size_t Idle = 8;
    std::map<std::string, Kept, std::less<>> benches;
    uint64_t uses{};
    Interrupt* ends{};
    std::chrono::milliseconds step_limit{};

    Expected<std::shared_ptr<ActorBench>> bench(const fs::path& directory, const Rooms& rooms, std::string_view type)
    {
        if (const auto it = benches.find(type); it != benches.end()) {
            it->second.used = ++uses;
            return it->second.bench;
        }
        const auto t = TypeName::of(type);
        if (!t) return make_error(ErrorCode::INVALID_ARGUMENT, "`{}` is no type of an actor", type);
        LOGOS_TRY(const auto programs, programs_in(directory / "modules" / t->version));
        LOGOS_TRY(const auto of, actor_in(*programs, *t));
        if (!room) { LOGOS_TRY(room, rooms.bench()); }
        std::shared_ptr<ActorBench> made;
        LOGOS_TRY_VOID(room->run(0, 0, {}, [&](Ctx& ctx, Storage&) -> Expected<void> {
            state_of(*ctx.session).given = programs;
            Run run(ctx);
            LOGOS_TRY(auto kind, make_kind(run, of.first, of.second));
            LOGOS_TRY(made, make_bench(*ctx.session, std::move(kind)));
            return {};
        }));
        made->within.interrupt = ends;
        made->step_limit = step_limit;
        std::vector<std::pair<uint64_t, std::string_view>> idle;
        for (const auto& [name, k]: benches) if (k.bench.use_count() == 1) idle.emplace_back(k.used, name);
        if (idle.size() >= Idle) benches.erase(benches.find(std::ranges::min(idle).second));
        benches.emplace(type, Kept{made, ++uses});
        return made;
    }
};

class Server;

// ---- An actor in its shard

// What goes out of the shards: the type, and the body's message.
Expected<actors::Bytes> outside(const std::string& type, const FromBody& m)
{
    LOGOS_TRY(const auto bytes, message(m));
    PackWriter to;
    to.text(type);
    to.out.insert(to.out.end(), bytes.begin(), bytes.end());
    return std::move(to.out);
}

class InShard final: public actors::Body {
public:
    InShard(Server& host, std::shared_ptr<ActorBench> on, std::string type, std::string self): host_(host), type_(std::move(type)), body(std::move(on), std::move(self)) {}

    Expected<bool> open(circuit::Shelf& shelf) override { return body.open(shelf); }
    Expected<void> write(circuit::Shelf& shelf) override { return body.write(shelf); }
    void done(bool committed) noexcept override { body.done(committed); }
    std::optional<int64_t> wake() const override
    {
        const auto t = body.wake();
        return t ? ms_of(*t) : std::nullopt;
    }
    bool asks() const override { return body.asks(); }
    size_t bytes() const override { return body.bytes(); }
    Expected<void> take(const actors::Entry& entry, std::vector<actors::Message>& out) override;
    Expected<bool> follow(actors::Body& before, const actors::Entry& entry, std::vector<actors::Message>& out) override;

    const std::string& type() const noexcept { return type_; }

private:
    Server& host_;
    const std::string type_;

    Expected<void> told(const FromBody& m, std::vector<actors::Message>& out) const;
    Expected<void> passed(const std::vector<actors::Message>& sent, std::vector<actors::Message>& out) const;     // the body's

public:
    ActorBody body;
};

// ---- The host

class Server final: public ActorServer {
public:
    Server(std::string directory, Rooms rooms): directory_(std::move(directory)), rooms_(std::move(rooms)) {}
    ~Server() override
    {
        // Their threads use the pointer till they have ended, and reset() clears it first.
        if (shards_) shards_.get_deleter()(shards_.get());
        (void)shards_.release();
        ends_soon(false);
    }

    Expected<void> begin(const Settings& settings)
    {
        clock_ = settings.clock;
        step_limit_ = settings.step_limit;
        std::error_code ec;
        fs::create_directories(directory_ / "modules", ec);
        if (ec) return make_error(ErrorCode::IO, "{}: {}", directory_.string(), ec.message());
        // The key has its name when the shards are made, so that a key without shards says that they are lost.
        const fs::path key = directory_ / KEY, first = directory_ / "key.new";
        const bool fresh = !fs::exists(key);
        if (fresh && !fs::exists(first)) {
            if (fs::exists(directory_ / SHARDS)) return make_error(ErrorCode::CORRUPT_DATA, "{} has actors, and the key of their identifiers is gone", directory_.string());
            std::random_device chance;
            std::string bytes;
            while (bytes.size() < KeyBytes) bytes += char(uint8_t(chance()));
            LOGOS_TRY_VOID(write_file(first, bytes + seal_of(bytes)));
            LOGOS_TRY_VOID(store::flush_directory(directory_.parent_path()));
        }
        LOGOS_TRY(key_, read_file(fresh ? first : key));
        // Another key would make all identifiers those of nobody.
        if (key_.size() <= KeyBytes || key_.substr(KeyBytes) != seal_of(key_.substr(0, KeyBytes))) {
            return make_error(ErrorCode::CORRUPT_DATA, "{} is damaged, and the actors' identifiers are made with it", (fresh ? first : key).string());
        }
        key_.resize(KeyBytes);
        actors::Shards::Settings s;
        s.shards = settings.shards;
        s.make = fresh;
        s.threads = settings.threads;
        s.pin = settings.pin;
        s.cpus = settings.cpus;
        s.clock = settings.clock;
        s.leaving = [this] { shops().erase(this); };
        s.shard.durable = settings.durable;
        s.shard.two_flushes = settings.two_flushes;
        s.shard.cache_mb = settings.cache_mb;
        s.shard.longest = settings.longest;
        s.shard.refused_kept = KeptRefused;
        // Each of the shards has its part. A directory that is there may have another number of them.
        s.memory = settings.memory_mb << 20;
        // The shards run before open() returns them, and what a crash left goes out at once: it waits for `shards_`.
        auto opened = actors::Shards::open(directory_.string(), s,
            [this](std::string_view type, uint64_t actor) { return body(type, actor); },
            [this](uint64_t shard, const actors::Shard::Out& o) {
                has_shards_.wait();
                return shards_ && went_out(shard, o);
            });
        if (opened) shards_ = std::move(*opened);
        has_shards_.count_down();
        if (!opened) return std::unexpected(std::move(opened.error()));
        if (fresh) { LOGOS_TRY_VOID(rename_file(first, key)); }
        const auto stats = shards_->stats();
        for (size_t i = 0; i < stats.size(); i++) {
            if (!stats[i].loss.empty()) dropped_points_.emplace_back(i, stats[i].loss);
        }
        // What its actors were told, or are.
        std::promise<Expected<actors::Shards::Types>> all;
        shards_->types([&](Expected<actors::Shards::Types> t) { all.set_value(std::move(t)); });
        LOGOS_TRY(auto types, all.get_future().get());
        told_ = std::move(types.told);
        std::map<std::string, std::string, std::less<>> only;
        for (const auto& [type, n]: types.actors) {
            const auto [it, first] = only.emplace(actors::kind_of(type), type);
            if (!first) it->second.clear();
        }
        told_.merge(only);
        return {};
    }

    std::vector<std::pair<size_t, std::string>> dropped_points() const override { return dropped_points_; }

    // ---- Names

    std::string id_of(uint64_t actor) const
    {
        const auto h = keyed_hash(key_, std::format("actor {}", actor));
        return std::format("{:08x}-{:04x}-{:04x}-{}-{}", actor >> 32, (actor >> 16) & 0xffff, actor & 0xffff, hex(std::span(h).first(2)), hex(std::span(h).subspan(2, 6)));
    }
    std::optional<uint64_t> number_of(std::string_view id) const override
    {
        if (id.size() != 36) return std::nullopt;
        uint64_t n = 0;
        for (const char c: id.substr(0, 18)) {
            if (c == '-') continue;
            const int d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
            if (d < 0) return std::nullopt;
            n = n << 4 | uint64_t(d);
        }
        return id_of(n) == id ? std::optional(n) : std::nullopt;
    }
    Expected<std::string> name(Ctx& ctx) override
    {
        for (;;) {
            auto mine = std::make_shared<Answer<void>>();
            size_t asks = 0;
            std::optional<uint64_t> n;
            {
                const std::lock_guard guard(lock_);
                if (stopped_) return stopped();
                if (!names_.empty()) {
                    // In turn from the shards' blocks, so that actors made one after another do not share a shard.
                    Names b = names_.front();
                    names_.pop_front();
                    n = b.next++;
                    left_--;
                    if (b.next != b.end) names_.push_back(b);
                }
                else wanting_.push_back(mine);
                if (left_ < shards_->size() * Block / 4 && !asked_) asked_ = asks = shards_->size();      // one block of each
            }
            while (asks-- > 0) shards_->reserve(Block, [this](Expected<uint64_t> first) { named(std::move(first)); });
            if (n) return id_of(*n);
            LOGOS_TRY_VOID(wait_for(ctx, mine));      // others may have taken them all
        }
    }

    Expected<std::string> type(const Texts& texts, std::string_view module, std::string_view actor) override
    {
        const std::string r = std::format("{}.{}@{}", module, actor, texts.version);
        {
            const std::lock_guard guard(lock_);
            told_.try_emplace(std::string(actors::kind_of(r)), r);
            if (versions_.contains(texts.version)) return r;
        }
        const fs::path file = directory_ / "modules" / texts.version;
        PackWriter to;
        to.number(texts.all.size());
        for (const auto& [name, text]: texts.all) {
            to.text(name);
            to.text(text);
        }
        const std::string_view bytes{reinterpret_cast<const char*>(to.out.data()), to.out.size()};
        // One that is there and damaged is made whole here.
        if (const auto was = fs::exists(file) ? read_file(file) : Expected<std::string>(); !was || *was != bytes) { LOGOS_TRY_VOID(write_file(file, bytes)); }
        const std::lock_guard guard(lock_);
        versions_.insert(texts.version);
        return r;
    }

    // ---- New versions

    Expected<std::map<std::string, uint64_t, std::less<>>> types(Ctx& ctx, bool followed) override
    {
        auto a = std::make_shared<Answer<actors::Shards::Types>>();
        shards_->types([a](Expected<actors::Shards::Types> r) { a->set(r ? std::move(r) : Expected<actors::Shards::Types>(of_shards(r.error()))); }, followed);
        LOGOS_TRY(auto all, wait_for(ctx, a));
        return std::move(all.actors);
    }
    Expected<std::shared_ptr<const ActorKind>> kind(Run& run, const std::string& type) override
    {
        const auto t = TypeName::of(type);
        if (!t) return make_error(ErrorCode::INVALID_ARGUMENT, "`{}` is no type of an actor", type);
        LOGOS_TRY(auto programs, programs_in(directory_ / "modules" / t->version));
        LOGOS_TRY(const auto of, actor_in(*programs, *t));
        const Modules held(state_of(run.session()), std::move(programs));
        return make_kind(run, of.first, of.second);
    }
    Types told() const override
    {
        const std::lock_guard guard(lock_);
        return told_;
    }
    uint64_t next_types() override
    {
        const std::lock_guard guard(lock_);
        return ++types_given_;
    }
    void tell(uint64_t number, const Types& types) override
    {
        std::vector<std::shared_ptr<Answer<void>>> all;
        {
            const std::lock_guard order(telling_);
            for (const auto& [kind, type]: types) {
                std::string now;
                {
                    const std::lock_guard guard(lock_);
                    auto& last = told_by_[kind];
                    if (last < number) {
                        last = number;
                        told_[kind] = type;
                    }
                    now = told_[kind];                        // of a later transaction, maybe: once more, to wait for it
                }
                all.push_back(std::make_shared<Answer<void>>());
                follow(std::move(now), all.back(), 0);
            }
        }
        for (const auto& a: all) (void)wait_out(a);           // stopped: they are told at the next start
    }

    // ---- Messages

    void send(Given m, uint64_t call) override
    {
        const uint64_t actor = m.actor;
        const auto bytes = std::make_shared<const actors::Bytes>(m.message);
        const auto then = [this, actor, call, bytes](Expected<void> r) {
            if (r) return;
            const Error e = of_shards(r.error()).error();
            if (call) failed(call, e);
            else shards_->lose(actor, sql_message(e), *bytes);
        };
        if (m.type.empty()) shards_->send(actor, std::move(m.message), then);
        else shards_->make(m.type, actor, std::move(m.message), then);
    }
    Expected<bool> takes(Ctx& ctx, uint64_t actor, uint64_t mine) override
    {
        {
            const std::lock_guard guard(lock_);
            if (stopped_) return stopped();
            if (const auto it = room_.find(actor); it != room_.end() && it->second > 0) {
                it->second--;
                return true;
            }
        }
        auto a = std::make_shared<Answer<uint64_t>>();
        shards_->room(actor, [a](Expected<uint64_t> r) { a->set(r ? std::move(r) : Expected<uint64_t>(of_shards(r.error()))); });
        LOGOS_TRY(const uint64_t room, wait_for(ctx, a));
        if (room <= mine) return false;
        const std::lock_guard guard(lock_);
        if (room_.size() >= KnownRooms) room_.clear();
        room_[actor] = room - mine - 1;
        return true;
    }
    Expected<void> give(std::vector<Given> all) override
    {
        auto a = std::make_shared<Answer<void>>();
        shards_->give(std::move(all), [a](Expected<void> r) { a->set(r ? std::move(r) : Expected<void>(of_shards(r.error()))); });
        return wait_out(a);
    }

    // ---- The outbox

    uint64_t mark() const override
    {
        const auto h = keyed_hash(key_, "outbox");
        uint64_t r = 0;
        for (size_t i = 0; i < 8; i++) r = r << 8 | h[i];
        return r;
    }
    uint64_t carried() const override
    {
        const std::lock_guard guard(lock_);
        return std::max(carried_, shards_->carried());
    }
    uint64_t delivered() const override
    {
        const std::lock_guard guard(lock_);
        return on_way_.empty() ? carried_ : *on_way_.begin() - 1;
    }
    void expect(uint64_t first, std::vector<Given> all) override
    {
        const std::lock_guard guard(lock_);
        expected_.erase(expected_.lower_bound(first), expected_.end());        // of a commit that failed
        for (auto& m: all) expected_.emplace(first++, std::move(m));
    }
    void carry(uint64_t up_to) override
    {
        const std::lock_guard order(carrying_);
        std::vector<std::pair<uint64_t, Given>> now;
        {
            const std::lock_guard guard(lock_);
            const auto end = expected_.upper_bound(up_to);
            for (auto it = expected_.begin(); it != end; ++it) {
                on_way_.insert(it->first);
                now.emplace_back(it->first, std::move(it->second));
            }
            expected_.erase(expected_.begin(), end);
            carried_ = std::max(carried_, up_to);
        }
        for (auto& [n, m]: now) {
            shards_->carry(n, std::move(m), [this, n] {
                const std::lock_guard guard(lock_);
                on_way_.erase(n);
            });
        }
    }
    Expected<void> resume(Database& session) override { return rooms_.resume(session, *this); }

    Expected<Val> answer(Ctx& ctx, const std::function<Expected<void>(uint64_t)>& go) override
    {
        auto a = std::make_shared<Answer<actors::Bytes>>();
        const uint64_t call = ++last_call_;
        {
            const std::lock_guard guard(lock_);
            if (stopped_) return stopped();
            calls_[call] = a;
        }
        struct Gone {
            Server& s;
            uint64_t call;
            ~Gone()
            {
                const std::lock_guard guard(s.lock_);
                s.calls_.erase(call);
            }
        } gone{*this, call};
        LOGOS_TRY_VOID(go(call));
        LOGOS_TRY(const auto bytes, [&] {
            const Outside outside(*ctx.session, "actor");
            return wait_for(ctx, a);
        }());
        LOGOS_TRY(auto m, read_from_body(bytes));
        auto& r = std::get<ReplyMessage>(m);
        if (r.state.empty()) return std::move(r.value);
        return sql_error_detail_hint(r.state, std::move(r.what), r.detail, r.hint);
    }
    // One that never got to its actor.
    void failed(uint64_t call, const Error& e)
    {
        auto bytes = message(FromBody(error_reply(call, e)));
        if (bytes) answered(call, std::move(*bytes));
    }

    Expected<Val> ask(Ctx& ctx, const std::string& id, const std::string& from, const std::string& kind, const std::string& fn, std::span<const Val> args) override
    {
        const auto n = number_of(id);
        if (!n) return nobody();
        // The values go to the other thread as bytes: they count their owners, and not for two threads.
        PackWriter to;
        to.number(args.size());
        for (const auto& v: args) { LOGOS_TRY_VOID(pack(v, to)); }
        auto a = std::make_shared<Answer<actors::Bytes>>();
        shards_->look(*n, [this, a, from, kind, fn, given = std::move(to.out)](actors::Body& b) {
            a->set([&]() -> Expected<actors::Bytes> {
                PackReader r(given);
                std::vector<Val> vs;
                for (size_t k = r.count(); k > 0; k--) {
                    LOGOS_TRY(auto v, unpack(r));
                    vs.push_back(std::move(v));
                }
                LOGOS_TRY(const auto v, static_cast<InShard&>(b).body.ask(from, kind, fn, std::move(vs), time_of(now())));
                PackWriter w;
                LOGOS_TRY_VOID(pack(v, w));
                return std::move(w.out);
            }());
        }, [a](Expected<void> r) { if (!r) a->set(of_shards(r.error())); });
        LOGOS_TRY(const auto bytes, wait_for(ctx, a));
        PackReader r(bytes);
        return unpack(r);
    }

    Expected<std::string> examine(Ctx& ctx, const std::string& id, bool would, const std::string& facts, const Actors::May& may) override
    {
        const auto n = number_of(id);
        if (!n) return nobody();
        const auto of = [&](std::function<Expected<std::string>(ActorBody&)> fn) -> Expected<std::string> {
            auto a = std::make_shared<Answer<std::string>>();
            shards_->look(*n, [a, fn = std::move(fn)](actors::Body& b) { a->set(fn(static_cast<InShard&>(b).body)); }, [a](Expected<void> r) { if (!r) a->set(of_shards(r.error())); });
            return wait_for(ctx, a);
        };
        LOGOS_TRY(const auto module, of([](ActorBody& b) -> Expected<std::string> { return b.kind().module(); }));
        LOGOS_TRY_VOID(may(module));
        return of([this, would, facts](ActorBody& b) { return would ? b.would(facts, time_of(now())) : b.why(facts); });
    }

    Expected<SqlRows> rows(Ctx& ctx, std::string_view module, std::string_view actor, std::string_view state, const std::vector<WantedColumn>& columns, const std::optional<std::string>& id) override
    {
        struct Part {
            TextPool pool;
            std::vector<std::vector<Value>> rows;
        };
        struct Whole {
            std::vector<std::shared_ptr<Part>> parts;
            std::vector<std::vector<Value>> rows;
        };
        auto whole = std::make_shared<Whole>();
        SqlRows r;
        r.types.push_back(SqlType{TypeId::uuid});
        for (const auto& c: columns) r.types.push_back(c.type);
        // In an actor's thread.
        const auto read = [module = std::string(module), actor = std::string(actor), state = std::string(state), columns](const InShard& b, Part& to) -> Expected<void> {
            const auto& kind = b.body.kind();
            if (kind.module() != module || kind.actor().name != actor) return {};
            const auto other = [&](std::string what) {
                return sql_error_detail_hint("55000", std::format("the actor {} has another version of `{}`, {}", b.body.self_id(), module, what), {}, "if it could not take the new one, `select * from reeve_refused` says why");
            };
            const int k = kind.relation(state);
            if (k < 0 || kind.relations[size_t(k)].is != Rel::state) return other(std::format("which has no state `{}`", state));
            const auto& of = kind.relations[size_t(k)].columns;
            std::vector<int> from;
            for (const auto& c: columns) {
                const auto at = std::ranges::find(of, c.name, &ActorKind::Column::name);
                if (at == of.end() ? !c.null : at->type.id != c.type.id || at->type.elem != c.type.elem) return other(std::format("whose state `{}` has no column `{} {}`", state, c.name, type_name(c.type)));
                from.push_back(at == of.end() ? -1 : int(at - of.begin()));
            }
            LOGOS_TRY(const auto self, parse_value(b.body.self_id(), SqlType{TypeId::uuid}, to.pool));
            return b.body.rows(size_t(k), [&](std::span<const Value> row) -> Expected<void> {
                auto& x = to.rows.emplace_back();
                x.push_back(self);
                for (size_t i = 0; i < from.size(); i++) x.push_back(from[i] < 0 ? Value::null_of(columns[i].type.id) : own(row[size_t(from[i])], to.pool));
                return {};
            });
        };
        const auto add = [&](std::shared_ptr<Part> p) -> Expected<void> {
            std::ranges::move(p->rows, std::back_inserter(whole->rows));
            p->rows.clear();
            whole->parts.push_back(std::move(p));
            return {};
        };
        using Wanted = std::shared_ptr<Part>;
        if (id) {
            const auto n = number_of(*id);
            if (n) {
                auto a = std::make_shared<Answer<Wanted>>();
                shards_->look(*n, [a, read](actors::Body& b) {
                    auto p = std::make_shared<Part>();
                    auto st = read(static_cast<InShard&>(b), *p);
                    a->set(st ? Expected<Wanted>(std::move(p)) : Expected<Wanted>(Unexpected(std::move(st.error()))));
                }, [a](Expected<void> r) {
                    if (r) return;
                    if (error_code(r.error()) == ErrorCode::NOT_FOUND) a->set(std::make_shared<Part>());
                    else a->set(of_shards(r.error()));
                });
                LOGOS_TRY(auto p, wait_for(ctx, a));
                LOGOS_TRY_VOID(add(std::move(p)));
            }
        }
        else {
            const std::string prefix = std::format("{}.{}@", module, actor);
            for (uint64_t shard = 0; shard < shards_->size(); shard++) {
                auto listed = std::make_shared<Answer<std::vector<uint64_t>>>();
                shards_->inside(shard, [listed, prefix](actors::Shard& s) {
                    std::vector<uint64_t> all;
                    auto st = s.actors([&](uint64_t n, std::string_view type) {
                        if (type.starts_with(prefix)) all.push_back(n);
                        return true;
                    });
                    listed->set(st ? Expected<std::vector<uint64_t>>(std::move(all)) : Expected<std::vector<uint64_t>>(Unexpected(std::move(st.error()))));
                }, [listed](Expected<void> r) { if (!r) listed->set(of_shards(r.error())); }, true);
                LOGOS_TRY(const auto all, wait_for(ctx, listed));
                // Some at a time: its other actors go on in between.
                for (size_t from = 0; from < all.size(); from += Batch) {
                    auto a = std::make_shared<Answer<Wanted>>();
                    std::vector<uint64_t> some(all.begin() + ptrdiff_t(from), all.begin() + ptrdiff_t(std::min(all.size(), from + Batch)));
                    shards_->inside(shard, [a, read, some = std::move(some)](actors::Shard& s) {
                        auto p = std::make_shared<Part>();
                        Expected<void> st{};
                        for (const uint64_t n: some) {
                            auto looked = s.look(n, [&](actors::Body& b) { st = read(static_cast<InShard&>(b), *p); });
                            if (!looked && error_code(looked.error()) != ErrorCode::NOT_FOUND) st = std::move(looked);
                            if (!st) break;
                        }
                        a->set(st ? Expected<Wanted>(std::move(p)) : Expected<Wanted>(Unexpected(std::move(st.error()))));
                    }, [a](Expected<void> r) { if (!r) a->set(of_shards(r.error())); });
                    LOGOS_TRY(auto p, wait_for(ctx, a));
                    LOGOS_TRY_VOID(add(std::move(p)));
                }
            }
        }
        r.rows = std::shared_ptr<const std::vector<std::vector<Value>>>(whole, &whole->rows);
        return r;
    }

    // ---- Actions

    std::shared_ptr<Action> next() override
    {
        for (;;) {
            Told told;
            {
                const std::lock_guard guard(lock_);
                if (stopped_ || no_actions_) return nullptr;
                if (!tries_.empty()) {
                    auto a = std::move(tries_.front());
                    tries_.pop_front();
                    running_.push_back(a);
                    return a;
                }
                idle_.push_back(&told);
            }
            told.wait();
            const std::lock_guard guard(lock_);
            std::erase(idle_, &told);
        }
    }

    size_t waiting() const override
    {
        const std::lock_guard guard(lock_);
        return tries_.size();
    }

    void run(Database& session, const std::shared_ptr<Action>& a) override
    {
        {
            const std::lock_guard guard(a->lock);
            a->runs = rooms_.interrupt(session);
            if (a->cancelled) a->runs->request();
        }
        const auto ended = [&] {
            const std::lock_guard guard(a->lock);
            a->runs.reset();
        };
        if (!begins(*a)) {
            ended();
            return forget(a);
        }
        ActionRun action{id_of(a->actor), a->what.key};
        auto r = attempt(session, *a, action);
        ended();
        EndedMessage m;
        m.id = a->what.id;
        m.tries = a->what.tries;
        m.ok = bool(r);
        if (!r) {
            m.sure = action.nothing_done();
            m.why = stops() && has_sqlstate(r.error()) && sqlstate(r.error()) == "57014" ? "the server stopped while it ran"
                : has_sqlstate(r.error()) ? sql_message(r.error()) : std::string(r.error().message());
        }
        // Until the actor has it, the try is known here, if the actor asks.
        tell(a->actor, std::move(m), [this, a] { forget(a); });
    }

    Expected<std::vector<Refused>> refused() override
    {
        using Some = std::vector<Refused>;
        Some all;
        for (uint64_t shard = 0; shard < shards_->size(); shard++) {
            auto a = std::make_shared<Answer<Some>>();
            shards_->inside(shard, [this, a](actors::Shard& s) { a->set(refused(s)); }, [a](Expected<void> r) { if (!r) a->set(of_shards(r.error())); });
            LOGOS_TRY(auto some, wait_out(a));
            std::ranges::move(some, std::back_inserter(all));
        }
        std::ranges::stable_sort(all, {}, &Refused::time);
        return all;
    }

    void rest() override { shards_->rest(); }
    void end_actions() override
    {
        std::vector<std::shared_ptr<Action>> all;
        {
            const std::lock_guard guard(lock_);
            no_actions_ = true;
            for (auto* t: idle_) t->tell();
            all = running_;
        }
        for (const auto& a: all) cancel(*a);
        ends_soon(true);
    }
    Expected<void> stop() override
    {
        end_actions();
        auto r = shards_->stop();
        ends_soon(false);
        std::map<uint64_t, std::shared_ptr<Answer<actors::Bytes>>> calls;
        std::vector<std::shared_ptr<Answer<void>>> wanting;
        {
            const std::lock_guard guard(lock_);
            stopped_ = true;
            calls.swap(calls_);
            wanting.swap(wanting_);
        }
        for (const auto& [n, a]: calls) a->set(stopped());
        for (const auto& a: wanting) a->set(stopped());
        return r;
    }

    int64_t now() const { return clock_ ? clock_() : clock_now(); }

private:
    // A step that runs yet when the others had their time ends too, and its entry with it. From where the end begins, not where the shards
    // stop: a session that waits for a step is to end before that.
    void ends_soon(bool soon)
    {
        std::thread was;
        {
            const std::lock_guard guard(ends_lock_);
            if (soon && !ends_over_ && !ends_in_.joinable()) {
                ends_in_ = std::thread([this] {
                    std::unique_lock guard(ends_lock_);
                    if (!ends_told_.wait_for(guard, StopsAfter, [&] { return ends_over_; })) ends_.end();
                });
            }
            if (!soon) {
                ends_over_ = true;
                was = std::move(ends_in_);
            }
        }
        ends_told_.notify_all();
        if (was.joinable()) was.join();
    }

    static constexpr size_t Block = 64, Batch = 64, KeptRefused = 1000, KnownRooms = 100'000;
    static constexpr std::chrono::milliseconds StopsAfter{1000};

    const fs::path directory_;
    const Rooms rooms_;
    std::string key_;
    std::function<int64_t()> clock_;
    std::chrono::milliseconds step_limit_{};
    Interrupt ends_;
    std::mutex ends_lock_;
    std::condition_variable ends_told_;
    bool ends_over_{};
    std::thread ends_in_;
    mutable std::mutex lock_;
    struct Names { uint64_t next, end; };
    std::deque<Names> names_;                                 // that no actor has yet
    size_t left_{}, asked_{};                                 // how many, and how many blocks are on their way
    std::vector<std::shared_ptr<Answer<void>>> wanting_;
    std::set<std::string> versions_;
    std::map<uint64_t, std::shared_ptr<Answer<actors::Bytes>>> calls_;
    std::atomic<uint64_t> last_call_{uint64_t(std::random_device{}()) << 32};      // an answer to a call of an earlier run finds nobody
    std::deque<std::shared_ptr<Action>> tries_;
    std::vector<std::shared_ptr<Action>> running_;
    std::vector<Told*> idle_;
    std::unordered_map<uint64_t, uint64_t> room_;             // of actors that were asked: how many more they take without another question
    std::mutex carrying_;                                     // before lock_: one at a time, in the order of the numbers
    std::map<uint64_t, Given> expected_;                      // in the outbox, or about to be
    std::set<uint64_t> on_way_;
    std::mutex telling_;                                      // before lock_: the shards hear of types in the order of the commits
    Types told_;
    std::vector<std::pair<size_t, std::string>> dropped_points_;
    std::map<std::string, uint64_t, std::less<>> told_by_;    // the transactions' numbers
    uint64_t types_given_{};
    uint64_t carried_{};
    bool stopped_{}, no_actions_{};
    std::latch has_shards_{1};                                // that `shards_` is what it will be
    std::unique_ptr<actors::Shards> shards_;                  // the last: its threads use the others

    static Unexpected of_shards(const Error& e)
    {
        if (error_code(e) == ErrorCode::NOT_FOUND) return nobody();
        if (error_code(e) == ErrorCode::CLOSED) return stopped();
        return sql_error("58000", std::string(e.message()));
    }

    // Again if a shard's turn fails; a disk that says no for long has other troubles, and the next start tells them.
    void follow(std::string type, std::shared_ptr<Answer<void>> a, int tries)
    {
        shards_->follow(type, [this, type, a, tries](Expected<void> r) {
            if (r || error_code(r.error()) == ErrorCode::CLOSED || tries >= 100) return a->set(std::move(r));
            follow(type, a, tries + 1);
        });
    }

    void named(Expected<uint64_t> first)
    {
        std::vector<std::shared_ptr<Answer<void>>> all;
        {
            const std::lock_guard guard(lock_);
            if (first) {
                names_.push_back({*first, *first + Block});
                left_ += Block;
            }
            asked_--;
            all.swap(wanting_);
        }
        for (const auto& a: all) a->set(first ? Expected<void>() : Expected<void>(of_shards(first.error())));
    }

    // The thread's; a host's own goes when the thread leaves its shards.
    static std::map<const Server*, Workshop>& shops()
    {
        static thread_local std::map<const Server*, Workshop> all;
        return all;
    }

    Expected<std::unique_ptr<actors::Body>> body(std::string_view type, uint64_t actor)
    {
        auto& shop = shops()[this];
        shop.ends = &ends_;
        shop.step_limit = step_limit_;
        LOGOS_TRY(auto on, shop.bench(directory_, rooms_, type));
        return std::make_unique<InShard>(*this, std::move(on), std::string(type), id_of(actor));
    }

    void answered(uint64_t call, actors::Bytes bytes)
    {
        std::shared_ptr<Answer<actors::Bytes>> a;
        {
            const std::lock_guard guard(lock_);
            const auto it = calls_.find(call);
            if (it == calls_.end()) return;                   // it has gone, or was of an earlier run
            a = it->second;
        }
        a->set(std::move(bytes));
    }

    // In a shard's thread. False: a try, which is taken when it begins.
    bool went_out(uint64_t shard, const actors::Shard::Out& o)
    {
        PackReader from(o.bytes);
        const std::string type(from.text());
        const auto bytes = o.bytes.last(from.left());
        PackReader head(bytes);
        if (head.byte() == 1) {
            answered(head.number(), {bytes.begin(), bytes.end()});
            return true;
        }
        auto m = read_from_body(bytes);
        if (!m) {
            shards_->lose(o.from, std::string(m.error().message()), {});
            return true;
        }
        if (auto* t = std::get_if<TryMessage>(&*m)) {
            auto a = std::make_shared<Action>();
            a->actor = o.from;
            a->type = type;
            a->shard = shard;
            a->number = o.number;
            a->what = std::move(*t);
            const std::lock_guard guard(lock_);
            tries_.push_back(std::move(a));
            if (!idle_.empty()) {
                idle_.back()->tell();
                idle_.pop_back();
            }
            return false;
        }
        if (const auto* c = std::get_if<CancelMessage>(&*m)) {
            std::shared_ptr<Action> running;
            std::vector<uint64_t> gone;
            {
                const std::lock_guard guard(lock_);
                const auto it = [&](const auto& x) { return x->actor == o.from && x->what.id == c->id; };
                std::erase_if(tries_, [&](const auto& x) {
                    if (it(x)) gone.push_back(x->number);
                    return it(x);
                });
                const auto r = std::ranges::find_if(running_, it);
                if (r != running_.end()) running = *r;
            }
            for (const uint64_t n: gone) shards_->taken(shard, n, {});
            if (running) cancel(*running, true);
            return true;
        }
        if (const auto* q = std::get_if<QuestionMessage>(&*m)) {
            // Every try that was to come from this actor has come before the question.
            bool known;
            {
                const std::lock_guard guard(lock_);
                const auto it = [&](const auto& x) { return x->actor == o.from && x->what.id == q->id && x->what.tries == q->tries; };
                known = std::ranges::any_of(tries_, it) || std::ranges::any_of(running_, it);
            }
            if (!known) tell(o.from, {q->id, q->tries, false, false, "the server stopped while it ran"}, [] {});
        }
        return true;
    }

    // To an actor that waits for it: again if the shard's turn fails, but not if one of the two is gone.
    void tell(uint64_t actor, EndedMessage m, std::function<void()> then)
    {
        auto bytes = message(ToBody(std::move(m)));
        if (bytes) tell(actor, std::move(*bytes), std::move(then));
        else then();
    }
    void tell(uint64_t actor, actors::Bytes bytes, std::function<void()> then)
    {
        const auto again = std::make_shared<const actors::Bytes>(bytes);
        shards_->send(actor, std::move(bytes), [this, actor, again, then = std::move(then)](Expected<void> r) {
            if (r || error_code(r.error()) == ErrorCode::NOT_FOUND || error_code(r.error()) == ErrorCode::CLOSED) return then();
            tell(actor, *again, then);
        }, true);
    }

    bool stops() const
    {
        const std::lock_guard guard(lock_);
        return no_actions_;
    }
    void forget(const std::shared_ptr<Action>& a)
    {
        const std::lock_guard guard(lock_);
        std::erase(running_, a);
    }
    // A try begins: it will not be given again. One that may not begin twice waits till that is so.
    bool begins(Action& a)
    {
        const bool leaves = [&] {
            const std::lock_guard guard(a.lock);
            return a.withdrawn;
        }();
        if (!leaves && stops()) return false;                 // it is given after the next start
        if (leaves || !a.what.once) {
            shards_->taken(a.shard, a.number, {});
            return !leaves;
        }
        auto durable = std::make_shared<Answer<void>>();
        shards_->taken(a.shard, a.number, [durable](Expected<void> r) { durable->set(std::move(r)); });
        return bool(wait_out(durable));
    }

    static void cancel(Action& a, bool withdrawn = false)
    {
        const std::lock_guard guard(a.lock);
        a.cancelled = true;
        a.withdrawn |= withdrawn;
        if (a.runs) a.runs->request();
    }

    // In its thread: messages of steps, which say all of it, and those that never came to one.
    Expected<std::vector<Refused>> refused(actors::Shard& s)
    {
        std::vector<Refused> all;
        std::vector<uint64_t> who;
        LOGOS_TRY_VOID(s.refused([&](const actors::Shard::Refused& r) {
            Refused x{r.time, {}, id_of(r.actor), {}, {}, std::string(r.why)};
            std::vector<Val> args;
            if (r.why.empty()) {
                if (auto m = read_from_body(r.bytes)) {
                    if (auto* l = std::get_if<LostMessage>(&*m)) {
                        x.actor = std::move(l->to);
                        x.event = std::move(l->event);
                        x.why = std::move(l->why);
                        args = std::move(l->args);
                    }
                }
            }
            else if (auto m = read_to_body(r.bytes); m && !r.bytes.empty()) {
                if (auto* e = std::get_if<EventMessage>(&*m)) {
                    x.event = std::move(e->event);
                    x.module = std::move(e->from);
                    args = std::move(e->args);
                }
            }
            x.arguments = "[";
            for (const auto& v: args) {
                if (x.arguments.size() > 1) x.arguments += ", ";
                if (!to_json(v, x.arguments)) x.arguments += "null";
            }
            x.arguments += "]";
            all.push_back(std::move(x));
            who.push_back(r.actor);
            return true;
        }));
        for (size_t i = 0; i < all.size(); i++) {
            if (const auto type = s.type(who[i])) {
                if (const auto t = TypeName::of(*type)) all[i].module = t->module;
            }
        }
        return all;
    }

    Expected<void> attempt(Database& session, const Action& a, ActionRun& action)
    {
        const auto t = TypeName::of(a.type);
        LOGOS_TRY(const auto programs, programs_in(directory_ / "modules" / (t ? t->version : "")));
        LOGOS_TRY(const auto of, actor_in(*programs, *t));
        const Module& m = *of.first->module;
        int fn = -1;
        for (const int f: m.actors[size_t(of.second)].fns) {
            if (m.fns[size_t(f)]->kind == FnKind::action && m.fns[size_t(f)]->name == a.what.action) fn = f;
        }
        if (fn < 0) return fail("XX000", std::format("there is no action `{}`", a.what.action));
        return rooms_.run(session, t->module, [&](Ctx& ctx) -> Expected<void> {
            state_of(*ctx.session).given = programs;
            Run run(ctx);
            LOGOS_TRY(const auto v, run.attempt(of.first, fn, a.what.args, action));
            (void)v;
            return {};
        });
    }
    friend class InShard;
};

// What the shard is to say of an entry that failed; CLOSED stays that.
Unexpected refusal(const Error& e)
{
    if (error_code(e) == ErrorCode::CLOSED) return make_error(ErrorCode::CLOSED, "{}", e.message());
    return make_error(ErrorCode::INVALID_ARGUMENT, "{}", has_sqlstate(e) ? sql_message(e) : std::string(e.message()));
}

Expected<void> lost(const LostMessage& l, std::vector<actors::Message>& out)
{
    LOGOS_TRY(auto bytes, message(FromBody(l)));
    out.push_back({actors::LOST, std::move(bytes)});
    return {};
}

Expected<void> InShard::told(const FromBody& m, std::vector<actors::Message>& out) const
{
    LOGOS_TRY(auto bytes, outside(type_, m));
    out.push_back({actors::OUTSIDE, std::move(bytes)});
    return {};
}

Expected<void> InShard::passed(const std::vector<actors::Message>& sent, std::vector<actors::Message>& out) const
{
    for (auto& m: sent) {
        LOGOS_TRY(auto x, read_from_body(m.bytes));
        if (auto* s = std::get_if<SendMessage>(&x)) {
            const auto n = host_.number_of(s->what.to);
            if (!n) {
                LOGOS_TRY_VOID(lost({s->what.to, s->what.event, "there is no such actor", std::move(s->what.args)}, out));
                continue;
            }
            LOGOS_TRY(auto bytes, message(ToBody(std::move(s->what))));
            out.push_back({*n, std::move(bytes)});
        }
        else if (const auto* l = std::get_if<LostMessage>(&x)) { LOGOS_TRY_VOID(lost(*l, out)); }
        else { LOGOS_TRY_VOID(told(x, out)); }
    }
    return {};
}

Expected<bool> InShard::follow(actors::Body& before, const actors::Entry& entry, std::vector<actors::Message>& out)
{
    std::vector<actors::Message> sent;
    if (auto r = body.follow(static_cast<InShard&>(before).body, {entry.number, time_of(entry.time), false, {}, false, entry.again}, sent); !r) {
        if (!spends(r.error())) return refusal(r.error());
        LOGOS_TRY_VOID(lost({body.self_id(), "upgrade", sql_message(r.error()), {}}, out));
        return false;
    }
    LOGOS_TRY_VOID(passed(sent, out));
    return true;
}

Expected<void> InShard::take(const actors::Entry& entry, std::vector<actors::Message>& out)
{
    const actors::Entry e{entry.number, time_of(entry.time), entry.tick, entry.bytes, entry.opened, entry.again};
    const bool bare = entry.tick || entry.opened;
    std::vector<actors::Message> sent;
    std::optional<EventMessage> event;
    if (!bare) {
        LOGOS_TRY(auto m, read_to_body(entry.bytes));
        if (auto* x = std::get_if<EventMessage>(&m)) event = std::move(*x);
    }
    if (auto r = body.take(e, sent); !r) {
        // An error of the program is the entry's outcome, the same whenever it is taken; the body is as before it.
        if (!spends(r.error()) || !body.usable()) {
            if (error_code(r.error()) == ErrorCode::CLOSED) return r;
            if (event && event->call) host_.failed(event->call, r.error());
            return refusal(r.error());
        }
        if (bare) {
            sent.clear();
            LOGOS_TRY_VOID(body.skip(e, sent));
        }
        if (event && event->call) { LOGOS_TRY_VOID(told(error_reply(event->call, r.error()), out)); }
        else {
            if (error_kind(r.error()) != "rejected") {
                LOGOS_TRY_VOID(lost({body.self_id(), event ? event->event : bare ? "a timer" : "an action's end", sql_message(r.error()), event ? event->args : std::vector<Val>()}, out));
            }
        }
        if (!bare) return {};
    }
    else if (event && event->call && !body.replied()) { LOGOS_TRY_VOID(told(ReplyMessage{event->call, Val()}, out)); }
    return passed(sent, out);
}

// ---- A session's

class SessionActors final: public Actors {
public:
    Expected<Val> make(Run& by, std::shared_ptr<const Program> p, int actor, std::vector<Val> args) override
    {
        LOGOS_TRY(const auto host, of(by, true));
        const bool waits = by.between_transactions();
        if (waits) { LOGOS_TRY_VOID(by.end_transaction()); }
        LOGOS_TRY(const auto texts, texts_of(*p, [&](std::string_view name) { return by.module(name); }));
        LOGOS_TRY(const auto type, host->type(texts, p->module->name, p->module->actors[size_t(actor)].name));
        LOGOS_TRY(const auto id, host->name(by.ctx()));
        const uint64_t number = *host->number_of(id);
        EventMessage m;
        m.to = id;
        m.from = p->module->name;
        m.event = "new";
        m.args = std::move(args);
        if (waits) {
            LOGOS_TRY(const auto v, host->answer(by.ctx(), [&](uint64_t call) -> Expected<void> {
                m.call = call;
                LOGOS_TRY(auto bytes, message(ToBody(m)));
                host->send({number, std::move(bytes), type}, call);
                return {};
            }));
            (void)v;
        }
        else {
            LOGOS_TRY(auto bytes, message(ToBody(std::move(m))));
            LOGOS_TRY_VOID(by.session().at_commit(by.ctx(), host, {number, type, std::move(bytes)}));
        }
        return actor_value(id);
    }
    Expected<Val> upgraded(Run&, std::shared_ptr<const Program>, int, Val) override { return fail("0A000", "`upgraded` belongs to a test"); }
    Expected<void> send(Run& by, EventMessage m) override
    {
        LOGOS_TRY(const auto host, of(by, false));
        const auto n = host ? host->number_of(m.to) : std::nullopt;
        if (!n) return nobody();
        LOGOS_TRY(auto bytes, message(ToBody(std::move(m))));
        return by.session().at_commit(by.ctx(), host, {*n, {}, std::move(bytes)});
    }
    Expected<Val> call(Run& by, EventMessage m) override
    {
        LOGOS_TRY_VOID(by.end_transaction());         // a step that comes after it is waited for
        LOGOS_TRY(const auto host, of(by, false));
        const auto n = host ? host->number_of(m.to) : std::nullopt;
        if (!n) return nobody();
        return host->answer(by.ctx(), [&](uint64_t call) -> Expected<void> {
            m.call = call;
            LOGOS_TRY(auto bytes, message(ToBody(m)));
            host->send({*n, std::move(bytes), {}}, call);
            return {};
        });
    }
    Expected<Val> ask(Run& by, const std::string& actor, const std::string& from, const std::string& kind, const std::string& fn, std::vector<Val> args) override
    {
        LOGOS_TRY(const auto host, of(by, false));
        if (!host) return nobody();
        return host->ask(by.ctx(), actor, from, kind, fn, args);
    }
    Expected<void> pass(Run&, int64_t) override { return fail("0A000", "`pass` moves the clock of a test", "outside of one the time goes by itself"); }
    void stub(const std::string&, const std::string&, Val) override {}
    Expected<Val> service(Run& by, const std::string& name, const Val& of, const std::string& fn, std::vector<Val> args) override { return call_service(by, {name, of}, fn, std::move(args)); }
    Expected<SqlRows> rows(Ctx& ctx, std::string_view module, std::string_view actor, std::string_view state, const std::optional<std::string>& id) override
    {
        LOGOS_TRY(const auto host, host_of(*ctx.session, false));
        if (!host) return SqlRows{};
        LOGOS_TRY(const auto p, module_named(ctx, module));
        const auto& all = p->module->actors;
        const auto a = std::ranges::find(all, actor, &Actor::name);
        const auto s = a == all.end() ? std::vector<Rel>::const_iterator() : std::ranges::find(a->rels, state, &Rel::name);
        if (a == all.end() || s == a->rels.end() || s->kind != Rel::state || !s->pub) return fail("42P01", std::format("the actor `{}.{}` has no open state `{}`", module, actor, state));
        Run run(ctx);
        std::vector<WantedColumn> columns;
        for (const auto& c: s->cols) {
            WantedColumn w{c.name, SqlType{TypeId::uuid}, c.type.opt || !c.type.given() || c.type.name == "any"};
            if (c.type.name != "actor") { LOGOS_TRY(w.type, run.type_of_column(*p, c.type)); }
            columns.push_back(std::move(w));
        }
        return host->rows(ctx, module, actor, state, columns, id);
    }
    Expected<std::string> examine(Ctx& ctx, const std::string& id, bool would, const std::string& facts, const May& may) override
    {
        LOGOS_TRY(const auto host, host_of(*ctx.session, false));
        if (!host) return nobody();
        return host->examine(ctx, id, would, facts, may);
    }
    // They are the session's (Session::at_commit), with its savepoints.
    uint64_t sent() override { return 0; }
    void take_back(uint64_t) override {}

private:
    static Expected<std::shared_ptr<ActorServer>> host_of(Session& s, bool make)
    {
        LOGOS_TRY(auto h, s.actor_host(make));
        return std::static_pointer_cast<ActorServer>(std::move(h));
    }
    static Expected<std::shared_ptr<ActorServer>> of(Run& by, bool make) { return host_of(by.session(), make); }
};

}

std::unique_ptr<Actors> session_actors() { return std::make_unique<SessionActors>(); }

Expected<std::shared_ptr<ActorServer>> host_if_any(Session& s)
{
    auto h = s.actor_host(false);
    if (!h) {
        if (has_sqlstate(h.error()) && sqlstate(h.error()) == "0A000") return nullptr;     // of no database that could have some
        return Unexpected(std::move(h.error()));
    }
    return std::static_pointer_cast<ActorServer>(std::move(*h));
}

Expected<ActorServer::Types> new_types(ActorServer& host, const SessionCatalog& cat, SessionState& st, const std::set<std::string>& changed)
{
    // An action's texts are those of its actor's version, and here the catalog's are wanted.
    const Modules held(st, nullptr);
    const auto module = [&](std::string_view name) { return module_in(cat, st, name); };
    auto told = host.told();
    for (const auto& name: changed) {
        if (const auto p = module(name)) {
            for (const auto& a: (*p)->module->actors) told.try_emplace(std::format("{}.{}", name, a.name));
        }
    }
    ActorServer::Types r;
    for (const auto& [kind, was]: told) {
        const auto of = TypeName::of(kind + "@");
        if (!of || !is_module(cat, of->module)) continue;     // its actors stay as they are
        auto now = [&]() -> Expected<std::string> {
            LOGOS_TRY(const auto p, module(of->module));
            if (!std::ranges::contains(p->module->actors, of->actor, &Actor::name)) return std::string();
            LOGOS_TRY(const auto texts, texts_of(*p, module));
            return host.type(texts, of->module, of->actor);
        }();
        if (!now) {
            if (has_sqlstate(now.error())) continue;          // a module that it uses is not there, or is no more what it was
            return Unexpected(std::move(now.error()));
        }
        if (!now->empty() && (*now != was || changed.contains(of->module))) r[kind] = *now;
    }
    return r;
}

Expected<Texts> texts_of(const Program& p, const ModuleNamed& module)
{
    std::map<std::string, std::string> all;               // `m/time`: a text of Deem's library as the module m has it
    std::vector<std::shared_ptr<const Program>> next{p.shared_from_this()};
    while (!next.empty()) {
        const auto x = std::move(next.back());
        next.pop_back();
        if (!all.emplace(x->module->name, x->text).second) continue;
        if (x->module->library) for (const auto& [name, text]: *x->module->library) all.emplace(x->module->name + "/" + name, text);
        for (const auto& u: x->module->uses) {
            if (u.service || all.contains(u.name)) continue;
            LOGOS_TRY(auto q, module(u.name));
            next.push_back(std::move(q));
        }
    }
    Texts r;
    for (auto& [name, text]: all) r.all.emplace_back(name, std::move(text));
    r.version = version_of(r);
    return r;
}

Expected<std::shared_ptr<ActorHost>> open_server(const std::string& directory, const ActorHost::Settings& settings, Rooms rooms)
{
    auto s = std::make_shared<Server>(directory, std::move(rooms));
    LOGOS_TRY_VOID(s->begin(settings));
    return std::shared_ptr<ActorHost>(std::move(s));
}

}

bool ActorHost::there(const std::string& directory)
{
    const std::filesystem::path at(directory);
    return std::filesystem::exists(at / reeve::SHARDS) || std::filesystem::exists(at / reeve::KEY);
}

}
