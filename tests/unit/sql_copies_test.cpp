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

// The databases of several servers that are a group (docs/msqld-copies-design.md, 12): MC1 to
// MC5. All databases are of the test's thread, each group's thread is its own.

#include "../../dsl-engine/sql/lib/storage/follower.hpp"
#include "../../dsl-engine/sql/lib/session/internal.hpp"
#include "../../dsl-engine/sql/lib/copies/copy.hpp"
#include "../../dsl-engine/sql/lib/copies/asking.hpp"

#include <iostream>
#include <memoria/fibers/fiber.hpp>
#include <memoria/sql/copies.hpp>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators_all.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <filesystem>
#include <fstream>
#include <random>
#include <set>
#include <thread>

using namespace memoria;
using namespace memoria::sql;
using namespace std::chrono_literals;
namespace fs = std::filesystem;

namespace {

using Clock = std::chrono::steady_clock;
using Raw = std::vector<uint8_t>;

template <typename T>
T must(Expected<T> r)
{
    if (!r) FAIL(to_string(r.error()));
    if constexpr (!std::is_void_v<T>) return std::move(*r);
}
Storage& storage(const Database& db) { return *DatabaseAccess::engine(db).st; }
std::string state(const Error& e) { return std::string(sqlstate(e)); }
std::string tried(Database& db, const std::string& text)
{
    auto r = db.exec(text);
    return r ? "ok" : state(r.error());
}
std::string ask(Database& db, const std::string& q)
{
    INFO(q);
    auto s = must(db.prepare(q));
    std::string out;
    while (must(s.step())) {
        if (!out.empty()) out += "; ";
        for (size_t i = 0; i < s.column_count(); i++) out += (i ? "," : "") + format(s.column(i)).value_or("null");
    }
    return out;
}
void pass(std::chrono::milliseconds time = 1ms) { fibers::this_fiber::sleep_for(time); }
bool until(const std::function<bool ()>& what, std::chrono::seconds most = 20s)
{
    const auto end = Clock::now() + most;
    while (!what()) {
        if (Clock::now() > end) return false;
        pass();
    }
    return true;
}

// Loses, doubles and delays messages, `bad` of a hundred each, and all between servers that are cut off from each other.
class Net {
public:
    std::atomic<unsigned> bad{0};
    explicit Net(uint64_t seed): dice_(seed) {}

    std::unique_ptr<actors::Links> links(uint64_t self) { return std::make_unique<End>(*this, self); }
    // One that hears nobody and is heard by nobody.
    void cut(uint64_t server) { const std::lock_guard guard(lock_); cut_.insert(server); }
    // It is heard, and hears nobody.
    void deafen(uint64_t server) { const std::lock_guard guard(lock_); deaf_ = server; }
    void heal() { const std::lock_guard guard(lock_); cut_.clear(); deaf_ = 0; }
    // The list of this server's links, as HrpcLinks::set_servers() has it. Before the first one it talks with everybody.
    void listed(uint64_t self, const GroupServers& now)
    {
        const std::lock_guard guard(lock_);
        lists_[self] = now.connected();
        for (const auto& [id, tell]: removed_) if (now.removed(id)) tell(self);
    }
    std::set<uint64_t> list(uint64_t self)
    {
        const std::lock_guard guard(lock_);
        std::set<uint64_t> r;
        for (const auto& [id, at]: lists_[self].all) r.insert(id);
        return r;
    }
    // Who is to hear that the server was removed; none: nobody any more.
    void removed(uint64_t self, std::function<void (uint64_t by)> tell)
    {
        const std::lock_guard guard(lock_);
        if (tell) removed_[self] = std::move(tell);
        else removed_.erase(self);
    }

private:
    struct Taker {
        std::mutex lock;
        actors::Links::Take take;
        actors::Links::Hear hear;
    };
    struct Note {
        uint64_t from{}, to{};
        Raw bytes;
    };
    struct End final: actors::Links {
        Net& net;
        const uint64_t self;
        End(Net& n, uint64_t s): net(n), self(s) {}
        Expected<void> start(Take take, Hear hear) override
        {
            auto t = std::make_shared<Taker>();
            t->take = std::move(take);
            t->hear = std::move(hear);
            const std::lock_guard guard(net.lock_);
            net.ends_[self] = std::move(t);
            return {};
        }
        void send(uint64_t, replication::Message m) override { net.send(self, std::move(m)); }
        void tell(uint64_t to, uint64_t, Raw note) override { net.tell({self, to, std::move(note)}); }
        void stop() noexcept override
        {
            std::shared_ptr<Taker> mine;
            {
                const std::lock_guard guard(net.lock_);
                mine = std::exchange(net.ends_[self], nullptr);
            }
            if (!mine) return;
            const std::lock_guard guard(mine->lock);
            mine->take = {};
            mine->hear = {};
        }
    };
    // With the lock. A server that runs and has a list without `from` refuses it, and says so if it was removed.
    bool connected(uint64_t from, uint64_t to)
    {
        if (cut_.contains(from) || cut_.contains(to) || to == deaf_) return false;
        const auto mine = lists_.find(from), theirs = lists_.find(to);
        if (mine != lists_.end() && !mine->second.all.contains(to)) return false;
        if (theirs == lists_.end() || theirs->second.all.contains(from)) return true;
        const auto there = ends_.find(to);
        const auto tell = removed_.find(from);
        if (there != ends_.end() && there->second && theirs->second.removed(from) && tell != removed_.end()) tell->second(to);
        return false;
    }
    // Those that are late may come when the server that they are for, or from, is another life of it.
    void tell(Note n)
    {
        std::vector<std::pair<std::shared_ptr<Taker>, Note>> out;
        {
            const std::lock_guard guard(lock_);
            const auto there = [&](const Note& x) { const auto it = ends_.find(x.to); return it == ends_.end() ? nullptr : it->second; };
            if (!connected(n.from, n.to)) return;
            const unsigned k = unsigned(dice_() % 100), b = bad;
            if (k < b) return;
            if (k < 2 * b) late_.push_back(n);
            if (k >= 2 * b && k < 3 * b) late_.push_back(std::move(n));
            else out.emplace_back(there(n), std::move(n));
            if (!late_.empty() && dice_() % 8 == 0) {
                for (auto& x: late_) if (!cut_.contains(x.from) && !cut_.contains(x.to)) out.emplace_back(there(x), std::move(x));
                late_.clear();
            }
        }
        for (auto& [to, x]: out) {
            if (!to) continue;
            const std::lock_guard guard(to->lock);
            if (to->hear) to->hear(x.from, 0, std::move(x.bytes));
        }
    }
    void send(uint64_t from, replication::Message m)
    {
        std::vector<std::pair<std::shared_ptr<Taker>, replication::Message>> out;
        {
            const std::lock_guard guard(lock_);
            const auto there = [&](const replication::Message& x) { const auto it = ends_.find(x.to); return it == ends_.end() ? nullptr : it->second; };
            if (!connected(from, m.to)) return;
            const unsigned n = unsigned(dice_() % 100), b = bad;
            if (n < b) return;
            if (n < 2 * b) out.emplace_back(there(m), m);
            if (n >= 2 * b && n < 3 * b) held_.push_back(std::move(m));
            else {
                out.emplace_back(there(m), std::move(m));
                for (auto& h: held_) if (!cut_.contains(h.from) && !cut_.contains(h.to)) out.emplace_back(there(h), std::move(h));
                held_.clear();
            }
        }
        for (auto& [to, x]: out) {
            if (!to) continue;
            const std::lock_guard guard(to->lock);
            if (to->take) to->take(0, std::move(x));
        }
    }
    std::mutex lock_;
    std::mt19937_64 dice_;
    std::map<uint64_t, std::shared_ptr<Taker>> ends_;
    std::set<uint64_t> cut_;
    std::map<uint64_t, GroupServers> lists_;
    std::map<uint64_t, std::function<void (uint64_t)>> removed_;
    uint64_t deaf_{};
    std::vector<replication::Message> held_;
    std::vector<Note> late_;
};

struct Dir {
    fs::path path;
    Dir()
    {
        static std::atomic<int> n{0};
        path = fs::temp_directory_path() / std::format("copies_{}_{}", ::getpid(), n++);
        fs::remove_all(path);
        fs::create_directories(path);
    }
    Dir(const Dir& d): Dir() { fs::copy(d.path, path, fs::copy_options::recursive); }
    Dir(Dir&& d) noexcept: path(std::exchange(d.path, {})) {}
    Dir& operator=(Dir&& d) noexcept { std::swap(path, d.path); return *this; }
    ~Dir() { std::error_code ec; if (!path.empty()) fs::remove_all(path, ec); }
    std::string file(uint32_t oid) const { return (path / std::format("{}.mdb", oid)).string(); }
};

// The databases that a group begins with.
Dir made(const std::vector<uint32_t>& oids, const std::string& setup)
{
    Dir d;
    for (const uint32_t oid: oids) {
        Database db = must(Database::open(d.file(oid), StoreKind::oltp));
        must(db.exec("create table t (id int primary key, s text)"));
        if (!setup.empty()) must(db.exec(setup));
    }
    return d;
}

// The system database's number in a group: roles are there, and the other databases are its cluster's.
constexpr uint32_t System = 1;
Dir made_with_system(const std::vector<uint32_t>& oids, const std::string& setup)
{
    Dir d;
    Database system = must(Database::open_cluster(d.file(System), {}));
    for (const uint32_t oid: oids) {
        if (oid == System) continue;
        Database db = must(Database::open(d.file(oid), StoreKind::oltp));
        must(db.set_database_oid(oid));
        must(db.set_cluster(system));
        must(db.exec("create table t (id int primary key, s text)"));
        if (!setup.empty()) must(db.exec(setup));
    }
    return d;
}

struct Running;
struct Server {
    struct One {
        std::optional<Database> db;
        std::shared_ptr<Copy> copy;
        fibers::fiber runs;
        std::string stopped;
        Database* idle{};               // a session with a transaction that writes, to be ended when the lead is lost
    };
    Net& net;
    const uint64_t id;
    size_t of;
    Dir dir;
    std::vector<uint32_t> oids;
    std::set<uint32_t> later;           // not run by open()
    std::map<uint64_t, GroupServers::One> told;         // it joins a group, and is told of these
    std::map<uint32_t, One> dbs;
    std::unique_ptr<Copies> copies;
    std::function<void (Copies::Settings&)> with;
    int busy{};                         // sessions of a test's that run
    int reading{};                      // and of these the ones that stay open between statements, unless it `quiets`
    bool quiets{};
    bool closing{};
    // States of other servers
    fibers::fiber takes;
    int states{};                       // how many came
    std::set<uint32_t> stayed;          // the last time
    bool holds{};                       // they are not taken: the next start does it
    int healed{};                       // databases that were opened again after an error of their disks
    std::function<std::shared_ptr<Running> (Server&)> before_reopen;       // what a session does at the last moment
    std::function<void (Running&)> after_reopen;        // it is closed: what the session was told

    Server(Net& net, uint64_t id, size_t of, const Dir& d, std::vector<uint32_t> oids, std::function<void (Copies::Settings&)> with = {}):
        net(net), id(id), of(of), dir(d), oids(std::move(oids)), with(std::move(with)) {}
    ~Server() { kill(false); }

    auto files() const { return [this](uint32_t oid, const std::string&) { return dir.file(oid); }; }
    Copy::Hooks hooks(One& o)
    {
        return {.end_writers = [&o] { if (Database* w = std::exchange(o.idle, nullptr)) (void)w->exec("rollback"); },
                .stopped = [&o](const std::string& why) { o.stopped = why; }};
    }
    // What msqld tells its sessions.
    void places(One& o)
    {
        Database::ServerHooks h;
        h.place = [c = std::weak_ptr(o.copy)]() -> std::optional<LogPlace> {
            const auto copy = c.lock();
            return copy ? std::optional(copy->place()) : std::nullopt;
        };
        std::vector<uint32_t> of;
        for (const auto& [oid, x]: dbs) if (&x == &o || oid == System) of.push_back(oid);
        h.fresh = [this, of](Clock::time_point until, std::function<bool ()> gives_up) { return copies->fresh(of, until, std::move(gives_up)); };
        o.db->set_server_hooks(std::move(h));
    }
    void take()
    {
        while (auto g = copies->next()) {
            if (!g->state) {
                // The only one that a test asks for: the database is opened again.
                One& o = dbs.at(g->statement.oid);
                if (g->statement.what != DatabaseStatement::What::RENAME || !o.copy) {
                    copies->done(*g, {}, "nobody does it here");
                    continue;
                }
                std::shared_ptr<Running> last;
                if (before_reopen) last = before_reopen(*this);
                o.copy->stop();
                (void)o.runs.join();
                if (last) after_reopen(*last);
                last.reset();
                o.copy.reset();
                o.db.reset();
                o.db.emplace(must(Copies::open_database(dir.file(g->statement.oid))));
                o.copy = must(copies->attach_new(g->statement.oid, *o.db, hooks(o)));
                places(o);
                copies->done(*g, {{g->statement.oid, o.copy}});
                o.runs = fibers::fiber([c = o.copy] { c->run(); });
                continue;
            }
            states++;
            stayed = g->stays;
            closing = true;
            while (holds || busy) {
                if (ends_) return;
                pass();
            }
            for (auto it = dbs.rbegin(); it != dbs.rend(); ++it) {
                One& o = it->second;
                if (g->stays.contains(it->first) || !o.copy) continue;
                o.copy->stop();
                if (o.runs.joinable()) (void)o.runs.join();
                o.copy.reset();
                o.db.reset();
                o.stopped.clear();
            }
            if (auto r = Copies::put_incoming(dir.path.string(), files()); !r && copies->status().removed) {
                copies->done(*g, {}, to_string(r.error()));
                closing = false;
                continue;
            }
            else must(std::move(r));
            Copies::Made made;
            for (const auto& [oid, name]: g->serves) {
                One& o = dbs[oid];
                o.db.emplace(must(Copies::open_database(dir.file(oid))));
                if (const auto system = dbs.find(System); oid != System && system != dbs.end()) must(o.db->set_cluster(*system->second.db));
                o.copy = must(copies->attach_new(oid, *o.db, hooks(o)));
                places(o);
                made.emplace_back(oid, o.copy);
            }
            copies->done(*g, made);
            for (const auto& [oid, c]: made) dbs[oid].runs = fibers::fiber([c] { c->run(); });
            closing = false;
        }
    }
    // What a session or the group meets when the disk of a database fails (docs/self-healing-design.md, 4).
    void sicken(uint32_t oid) { CopyAccess::of(*dbs.at(oid).copy).stop("the disk is gone", true); }
    // What msqld does then, when nobody has a session. False: another server's state comes, or the database can't be opened here.
    bool heal(uint32_t oid, const std::function<void ()>& meanwhile = {})
    {
        if (!until([&] { return !busy || closing; }) || closing) return false;
        busy++;
        One& o = dbs.at(oid);
        o.copy->stop();
        (void)o.runs.join();
        o.copy.reset();
        o.db.reset();
        if (meanwhile) meanwhile();
        o.stopped.clear();
        o.db.emplace(must(Copies::open_database(dir.file(oid))));
        auto c = must(copies->attach_again(oid, *o.db, hooks(o)));
        auto r = copies->opened_again(oid, c);
        CHECK(c.use_count() == 1);          // the group's thread is not to be the one that closes its store
        if (r) {
            o.copy = std::move(c);
            places(o);
            o.runs = fibers::fiber([c = o.copy] { c->run(); });
            healed++;
        }
        else {
            UNSCOPED_INFO(to_string(r.error()));
            c.reset();
            o.db.reset();
        }
        busy--;
        return bool(r);
    }
    void end_takes()
    {
        ends_ = true;
        if (copies) copies->end_statements();
        if (takes.joinable()) (void)takes.join();
        ends_ = closing = false;
    }
    bool ends_{};

    Expected<void> open()
    {
        LOGOS_TRY_VOID(Copies::put_incoming(dir.path.string(), files()));
        Copies::Settings s;
        s.self = id;
        for (uint64_t i = 1; i <= of; i++) s.servers[i] = {.host = std::format("host{}", i), .port = 7000};
        if (!told.empty()) s.servers = told, s.joins = true;
        s.directory = dir.path.string();
        s.links = net.links(id);
        s.follows = [this](const GroupServers& now) { net.listed(id, now); };
        s.tick = 10ms;
        s.state_every = 50ms;
        s.cache_mb = 4;
        s.point_every = 2ms;
        s.disk_every = 30ms;
        s.heals = true;
        s.copies_first = 20ms, s.copies_most = 200ms, s.copies_calm = 1s;
        if (with) with(s);
        LOGOS_TRY(copies, Copies::open(std::move(s)));
        net.removed(id, [c = copies.get()](uint64_t by) { c->was_removed(by); });
        for (const uint32_t oid: oids) {
            One& o = dbs[oid];
            if (!fs::exists(dir.file(oid))) continue;       // it is asked of the others
            LOGOS_TRY(auto db, Copies::open_database(dir.file(oid)));
            o.db.emplace(std::move(db));
        }
        if (const auto system = dbs.find(System); system != dbs.end()) {
            for (auto& [oid, o]: dbs) {
                if (oid != System && o.db && system->second.db) { LOGOS_TRY_VOID(o.db->set_cluster(*system->second.db)); }
            }
        }
        for (auto& [oid, o]: dbs) {
            if (!o.db) continue;
            LOGOS_TRY(o.copy, copies->attach(oid, *o.db, hooks(o)));
            places(o);
        }
        LOGOS_TRY_VOID(copies->start());
        for (auto& [oid, o]: dbs) if (o.copy && !later.contains(oid)) o.runs = fibers::fiber([c = o.copy] { c->run(); });
        takes = fibers::fiber([this] { take(); });
        return {};
    }
    void close_databases()
    {
        for (auto& [oid, o]: dbs) if (o.runs.joinable()) o.copy->stop();
        for (auto& [oid, o]: dbs) if (o.runs.joinable()) (void)o.runs.join();
    }
    void stop()
    {
        end_takes();
        close_databases();
        must(copies->stop());
        dbs.clear();
        net.removed(id, {});
        copies.reset();
    }
    // What the files have at this moment is what the next start finds.
    void kill(bool keep = true)
    {
        if (!copies) return;
        copies->halt();
        std::optional<Dir> then;
        if (keep) then.emplace(dir);
        end_takes();
        close_databases();
        dbs.clear();
        net.removed(id, {});
        copies.reset();
        if (then) dir = std::move(*then);
    }
    bool up() const { return copies != nullptr; }
    Database& db(uint32_t oid) { return *dbs.at(oid).db; }
    bool leads(uint32_t oid) const { return up() && !closing && sound(oid) && dbs.at(oid).copy->status().leads; }
    bool sound(uint32_t oid) const { return up() && dbs.at(oid).copy && dbs.at(oid).stopped.empty(); }
    // As msqld asks before it opens a session: nobody reads a last commit that may never be confirmed.
    bool usable(uint32_t oid) const { return sound(oid) && dbs.at(oid).copy->usable(); }
};

struct Group {
    Net net;
    std::vector<uint32_t> oids;
    std::vector<std::unique_ptr<Server>> servers;
    Group(size_t n, std::vector<uint32_t> oids, const std::string& setup, uint64_t seed = 1, std::function<void (Copies::Settings&)> with = {}):
        net(seed), oids(oids)
    {
        const Dir d = std::ranges::contains(oids, System) ? made_with_system(oids, setup) : made(oids, setup);
        for (uint64_t i = 1; i <= n; i++) servers.push_back(std::make_unique<Server>(net, i, n, d, oids, with));
        for (auto& s: servers) must(s->open());
    }
    // A new one, in an empty directory, that is told of the servers of this list.
    Server& comes(uint64_t number, const GroupServers& list, std::function<void (Copies::Settings&)> with = {})
    {
        servers.push_back(std::make_unique<Server>(net, number, 0, Dir(), oids, std::move(with)));
        servers.back()->told = list.all;
        must(servers.back()->open());
        return *servers.back();
    }
    // One that leads all databases that are led now.
    Server* leader(uint32_t oid)
    {
        Server* r = nullptr;
        for (auto& s: servers) {
            if (s->leads(oid) && (!r || s->copies->status().term > r->copies->status().term)) r = s.get();
        }
        return r;
    }
    Server& led(uint32_t oid)
    {
        Server* r = nullptr;
        REQUIRE(until([&] { return (r = leader(oid)) != nullptr; }));
        return *r;
    }
    std::string tell(uint32_t oid) const
    {
        std::string r;
        for (auto& s: servers) {
            if (!s->up()) continue;
            const auto st = s->dbs.at(oid).copy ? s->dbs.at(oid).copy->status() : Copy::Status{.stopped = "not there"};
            const auto of = s->copies->status();
            r += std::format("server {}: leads {}, doubt {}, {} of term {}, shown {}, stopped: {}; the group: leader {}, term {}, {} of {} entries, trouble: {}\n",
                             s->id, st.leads, st.doubt, st.number, st.term, st.shown, st.stopped, of.leader, of.term, of.confirmed, of.last, of.trouble);
        }
        return r;
    }
    // One other than `old` leads now.
    Server& another(uint32_t oid, const Server& old)
    {
        Server* now = nullptr;
        const bool there = until([&] { now = leader(oid); return now && now != &old; });
        if (!there) UNSCOPED_INFO(tell(oid));
        REQUIRE(there);
        return *now;
    }
    // Others that lead are cut off till they do no more.
    void make_lead(uint32_t oid, Server& s)
    {
        const bool there = until([&] {
            Server* now = leader(oid);
            if (now == &s) return true;
            if (now) {
                net.cut(now->id);
                (void)until([&] { return !now->leads(oid); }, 5s);
                net.heal();
            }
            return false;
        }, 40s);
        if (!there) UNSCOPED_INFO(tell(oid));
        REQUIRE(there);
    }
    // All that run have the same, and what the leader's sessions see.
    void same(uint32_t oid)
    {
        const auto level = [&] {
            std::set<std::pair<uint64_t, uint64_t>> places;
            for (auto& s: servers) {
                if (!s->up()) continue;
                if (!s->sound(oid) || s->closing) return false;
                const auto st = s->dbs.at(oid).copy->status();
                if (st.doubt || st.shown != st.number) return false;
                places.emplace(st.term, st.number);
            }
            return places.size() == 1 && leader(oid);
        };
        const bool is_level = until(level);
        if (!is_level) UNSCOPED_INFO(tell(oid));
        REQUIRE(is_level);
        Server* first = nullptr;
        for (auto& s: servers) {
            if (!s->up()) continue;
            if (first) CHECK(must(Follower::difference(storage(first->db(oid)), storage(s->db(oid)))) == "");
            else first = s.get();
        }
    }
};

// A statement of a session of its own, which may wait.
struct Running {
    Database db;
    std::string result;
    fibers::fiber f;
    Running(Server& s, uint32_t oid, std::string text): db(s.db(oid).session())
    {
        f = fibers::fiber([this, text = std::move(text)] {
            result = tried(db, text);
            if (result != "ok") (void)db.exec("rollback");
        });
    }
    ~Running() { if (f.joinable()) (void)f.join(); }
    bool ends(std::chrono::seconds most = 20s) { return until([&] { return !result.empty(); }, most); }
};

// A database's part with the test as the group.
struct Alone {
    Dir dir;
    std::optional<Database> db;
    std::shared_ptr<copies_impl::Channel> channel = std::make_shared<copies_impl::Channel>();
    std::shared_ptr<Copy> copy;
    fibers::fiber runs;
    int ended{};                    // how often its writers were to end
    std::string stopped;
    std::function<void ()> lost;    // no session writes from now on

    using Event = copies_impl::Event;
    using Piece = copies_impl::Piece;
    using Kind = Event::Kind;

    explicit Alone(const Dir& d, std::chrono::milliseconds point_every = 0ms, bool settled = true, std::chrono::milliseconds disk_every = 5ms): dir(d)
    {
        db.emplace(must(Copies::open_database(dir.file(5))));
        if (settled && storage(*db).doubt()) must(storage(*db).settle_doubt(true));
        channel->most = 100000;
        channel->bell = std::make_shared<copies_impl::Bell>();
        copy = CopyAccess::make(5, *db, channel, {.lost = [this] { if (lost) lost(); }, .end_writers = [this] { ended++; }, .stopped = [this](const std::string& why) { stopped = why; }}, 500, point_every, disk_every);
        runs = fibers::fiber([this] { copy->run(); });
    }
    ~Alone() { stop(); }
    void stop()
    {
        if (!runs.joinable()) return;
        copy->stop();
        (void)runs.join();
    }
    void say(Kind kind, uint64_t number = 0)
    {
        CHECK(channel->give({.kind = kind, .number = number}));
        settle();
    }
    void give(Piece p)
    {
        CHECK(channel->give({.kind = Kind::PIECE, .piece = std::move(p)}));
        settle();
    }
    void settle()
    {
        REQUIRE(until([&] { return channel->nothing_new(); }));
        pass(3ms);
    }
    std::vector<Piece> sent()
    {
        const std::lock_guard guard(channel->lock);
        channel->piece_bytes = 0;
        const auto all = std::exchange(channel->pieces, {});
        return {all.begin(), all.end()};
    }
    std::string on_disk()
    {
        const std::lock_guard guard(channel->lock);
        return channel->on_disk ? std::format("{}/{}", channel->on_disk->term, channel->on_disk->number) : "";
    }
    std::string shown()
    {
        const std::lock_guard guard(channel->lock);
        return channel->shown ? std::format("{}/{}", channel->shown->term, channel->shown->number) : "";
    }
    bool again() { const std::lock_guard guard(channel->lock); return std::exchange(channel->again, false); }
};

// Pieces of transactions that insert the rows 1, 2 and so on into t, the last one in several.
std::vector<std::vector<copies_impl::Piece>> transactions(const Dir& d, uint64_t term)
{
    Alone a(d);
    a.say(Alone::Kind::LEAD, term);
    std::vector<std::vector<copies_impl::Piece>> r;
    for (int i = 1; i <= 3; i++) {
        const std::string text = i < 3 ? std::format("insert into t values ({}, 'r')", i) : "insert into t select 2 + i, repeat('x', 100) from generate_series(1, 30) i";
        fibers::fiber f([&] { CHECK(tried(*a.db, text) == "ok"); });
        REQUIRE(until([&] { const std::lock_guard guard(a.channel->lock); return !a.channel->pieces.empty() && a.channel->pieces.back().flags & Alone::Piece::LAST; }));
        r.push_back(a.sent());
        a.say(Alone::Kind::AGREED, i);
        (void)f.join();
    }
    REQUIRE(r[2].size() > 2);
    return r;
}

// A log's disk whose writes fail, or wait.
struct Disk {
    std::atomic<bool> fails{}, stalls{};

    struct Device final: store::BlockDevice {
        std::unique_ptr<store::FileDevice> file;
        const Disk& disk;
        Device(std::unique_ptr<store::FileDevice> f, const Disk& disk): file(std::move(f)), disk(disk) {}
        Expected<void> sound() const
        {
            while (disk.stalls) std::this_thread::sleep_for(1ms);
            return disk.fails ? make_error(ErrorCode::IO, "the disk is gone") : Expected<void>{};
        }
        size_t alignment() const noexcept override { return file->alignment(); }
        uint64_t size() const noexcept override { return file->size(); }
        Expected<void> read(uint64_t pos, std::span<uint8_t> out) override { return file->read(pos, out); }
        Expected<void> write(uint64_t pos, std::span<const uint8_t> in) override
        {
            LOGOS_TRY_VOID(sound());
            return file->write(pos, in);
        }
        Expected<void> barrier() override
        {
            LOGOS_TRY_VOID(sound());
            return file->barrier();
        }
        Expected<void> grow(uint64_t size) override { return file->grow(size); }
        Expected<void> allocate(uint64_t pos, uint64_t length) override { return file->allocate(pos, length); }
        Expected<void> discard(uint64_t pos, uint64_t length) override { return file->discard(pos, length); }
        std::string describe() const override { return file->describe(); }
    };
    std::function<Expected<store::BlockDevicePtr> (const std::string&, bool)> device() const
    {
        return [this](const std::string& path, bool make) -> Expected<store::BlockDevicePtr> {
            LOGOS_TRY(auto file, store::FileDevice::open(path, {.create = make, .initial_size = make ? uint64_t(4) << 20 : 0}));
            return store::BlockDevicePtr(std::make_unique<Device>(std::move(file), *this));
        };
    }
};

constexpr uint32_t A = 5, B = 16384;

}

TEST_CASE("copies: an entry and the state's file are read as they were written, or not at all", "[sql][copies]")
{
    using namespace copies_impl;
    std::vector<std::pair<uint32_t, Piece>> pieces;
    pieces.emplace_back(5, Piece{{3, 7}, Piece::FIRST, Raw(300, 1)});
    pieces.emplace_back(4000000000u, Piece{{3, uint64_t(1) << 60}, Piece::FIRST | Piece::LAST, {}});
    pieces.emplace_back(5, Piece{{3, 7}, Piece::GONE, {9}});
    Heads heads;
    const Raw entry = entry_of(3, pieces, heads);
    const Heads again = must(heads_of(entry));
    CHECK(again.term == 3);
    REQUIRE(again.parts.size() == 3);
    for (size_t i = 0; i < 3; i++) {
        const Head& h = again.parts[i];
        CHECK(h.database == pieces[i].first);
        CHECK(h.number == pieces[i].second.place.number);
        CHECK(h.flags == pieces[i].second.flags);
        CHECK(h.from == heads.parts[i].from);
        CHECK(Raw(entry.begin() + long(h.from), entry.begin() + long(h.from + h.size)) == pieces[i].second.bytes);
    }
    for (size_t n = 0; n < entry.size(); n++) CHECK_FALSE(heads_of(std::span(entry).first(n)));
    Raw longer = entry;
    longer.push_back(0);
    CHECK_FALSE(heads_of(longer));

    Kept k;
    k.server = 2;
    k.last_oid = 16390;                         // databases that are gone had it, or one before
    k.state = {17, 3, {4, {{1, 2, 3}, {9}}}};
    k.servers = {{{1, {"10.0.0.1", 7000, "db1.lab"}}, {2, {"db 2", 1}}, {4, {"db4", 65535, "%4 x", true}}}, 7};
    k.servers_at = 23;
    k.databases[5] = {{3, 120}, ""};
    k.databases[16384] = {{2, 100}, "row 7\nof table t"};
    const std::string text = to_text(k);
    const Kept r = must(kept_of(text));
    CHECK(r.server == 2);
    CHECK(r.last_oid == 16390);
    CHECK(r.state == k.state);
    CHECK(r.servers == k.servers);
    CHECK(r.servers_at == 23);
    CHECK_FALSE(r.removed);
    REQUIRE(r.databases.size() == 2);
    CHECK(r.databases.at(5).on_disk == SWMRPlace{3, 120});
    CHECK(r.databases.at(5).stopped == "");
    CHECK(r.databases.at(16384).on_disk == SWMRPlace{2, 100});
    CHECK(r.databases.at(16384).stopped == "row 7 of table t");
    for (size_t i = 0; i < text.size(); i++) {
        std::string bad = text;
        bad[i] ^= 1;
        CHECK_FALSE(kept_of(bad));
        CHECK_FALSE(kept_of(text.substr(0, i)));
    }
    {
        Kept gone = k;
        gone.removed = true;
        CHECK(must(kept_of(to_text(gone))).removed);
        {
            Kept there = k;
            there.moves.all = {{1, {k.servers.all.at(1), {"10.0.0.9", 7001, "db 9"}}}, {4, {k.servers.all.at(4), {"db4", 1, "%4 x"}}}};
            const std::string with = to_text(there);
            Kept back = must(kept_of(with));
            CHECK(to_text(back) == with);
            CHECK(back.servers == k.servers);
            GroupServers to = k.servers;
            to.all[1] = {"10.0.0.9", 7001, "db 9"};
            to.all[4].port = 1;
            CHECK(back.moves.of(k.servers) == to);
            CHECK(back.moves.all.size() == 2);
            // The group has that list now, or another one.
            CHECK(back.moves.of(to) == to);
            CHECK(back.moves.all.empty());
            back = must(kept_of(with));
            GroupServers next = k.servers;
            next.all.erase(4);
            next.all[1].goes = true;
            CHECK(back.moves.of(next).all.at(1) == GroupServers::One{"10.0.0.9", 7001, "db 9", true});
            CHECK(back.moves.all.size() == 1);
        }
        // One of before there was a list.
        gone.servers = {};
        gone.servers_at = 0;
        CHECK(to_text(gone).find("servers") == std::string::npos);
        CHECK(must(kept_of(to_text(gone))).servers == GroupServers{});
    }
    const Raw list = entry_of(9, k.servers);
    const auto [term, servers] = must(servers_of(list));
    CHECK(term == 9);
    CHECK(servers == k.servers);
    for (size_t n = 0; n < list.size(); n++) CHECK_FALSE(servers_of(std::span(list).first(n)));
    Raw more = list;
    more.push_back(0);
    CHECK_FALSE(servers_of(more));
    CHECK_FALSE(servers_of(entry_of(9, GroupServers{{{8, {"a", 1}}}, 7})));          // a number that nobody gave
    CHECK_FALSE(servers_of(entry_of(9, GroupServers{{}, 7})));
    const Dir d;
    const std::string path = (d.path / "state").string();
    CHECK_FALSE(must(read_kept(path)));
    must(write_kept(path, k));
    CHECK(to_text(*must(read_kept(path))) == text);
}

TEST_CASE("copies: what two threads say to each other", "[sql][copies]")
{
    using namespace copies_impl;
    Channel c;
    c.most = 1000;
    c.bell = std::make_shared<Bell>();
    const auto piece = [](uint64_t n) { return Event{.kind = Event::Kind::PIECE, .piece = {{1, n}, 0, Raw(600, 1)}}; };
    CHECK(c.room());
    CHECK(c.give(piece(1)));
    CHECK(c.room());
    CHECK(c.give(piece(2)));
    CHECK_FALSE(c.room());
    CHECK(c.give({.kind = Event::Kind::AGREED, .number = 1}));
    CHECK(c.give({.kind = Event::Kind::AGREED, .number = 2}));     // instead of the one before
    CHECK(c.give({.kind = Event::Kind::LOST}));
    c.bell->on = false;
    auto all = c.take();
    CHECK(c.bell->on);                                             // it was waited for
    REQUIRE(all.size() == 4);
    CHECK(all[2].number == 2);
    CHECK(c.room());
    CHECK(c.nothing_new());

    // What was given before is given again, so it is not looked at any more.
    CHECK(c.give(piece(1)));
    CHECK(c.give({.kind = Event::Kind::STOP}));
    c.once_more();
    CHECK_FALSE(c.give(piece(2)));
    CHECK_FALSE(c.give({.kind = Event::Kind::LEAD}));
    CHECK_FALSE(c.room());
    all = c.take();
    REQUIRE(all.size() == 1);
    CHECK(all[0].kind == Event::Kind::STOP);
    CHECK(c.give({.kind = Event::Kind::STOP}));
    CHECK(c.take().size() == 1);

    Piece p{{1, 1}, 0, Raw(600, 1)};
    CHECK(c.send(p, true));
    p.bytes.resize(600);
    CHECK(c.send(p, true));
    p.bytes.resize(600);
    CHECK_FALSE(c.send(p, true));
    CHECK(p.bytes.size() == 600);
    CHECK(c.send(p, false));
}

namespace {

// A log that is the test's.
struct Script final: copies_impl::Confirmed {
    using Piece = copies_impl::Piece;
    using Kind = copies_impl::Event::Kind;
    struct One {
        Raw bytes;                      // none: the group's own
        uint64_t term{};
        bool own{};
        bool statement{};
    };
    std::vector<One> entries;
    uint64_t leads{};
    std::optional<uint64_t> statements_done;     // none: all are

    uint64_t last() const override { return entries.size(); }
    uint64_t term_at(uint64_t i) const override { return i ? entries.at(i - 1).term : 0; }
    uint64_t led() const override { return leads; }
    uint64_t done() const override { return statements_done.value_or(entries.size()); }
    Expected<std::optional<Entry>> entry(uint64_t i, bool) override
    {
        const One& e = entries.at(i - 1);
        if (e.statement) return Entry{{e.term, {}}, {}, true};
        if (e.bytes.empty()) return std::nullopt;
        LOGOS_TRY(copies_impl::Heads heads, copies_impl::heads_of(e.bytes));
        return Entry{std::move(heads), e.own ? std::span<const uint8_t>() : std::span(e.bytes)};
    }
    struct Part {
        uint64_t number{};
        uint8_t flags{};
        uint32_t oid{5};
        size_t size{100};
    };
    void add(uint64_t term, std::vector<Part> parts, bool own = false)
    {
        std::vector<std::pair<uint32_t, Piece>> pieces;
        for (const Part& p: parts) pieces.emplace_back(p.oid, Piece{{term, p.number}, p.flags, Raw(p.size, uint8_t(p.number))});
        copies_impl::Heads heads;
        entries.push_back({pieces.empty() ? Raw() : copies_impl::entry_of(term, pieces, heads), term, own});
    }
};
copies_impl::Feed feed(size_t most = 100000)
{
    copies_impl::Feed f;
    f.to = std::make_shared<copies_impl::Channel>();
    f.to->most = most;
    f.to->bell = std::make_shared<copies_impl::Bell>();
    return f;
}
std::string heard(copies_impl::Feed& f)
{
    if (f.to->nothing_new()) return "";
    std::string r;
    for (const auto& e: f.to->take()) {
        if (!r.empty()) r += ' ';
        switch (e.kind) {
            case Script::Kind::PIECE:
                CHECK(e.piece.bytes == Raw(e.piece.bytes.size(), uint8_t(e.piece.place.number)));
                r += std::format("{}/{}", e.piece.place.term, e.piece.place.number);
                if (e.piece.flags & Script::Piece::FIRST) r += 'F';
                if (e.piece.flags & Script::Piece::LAST) r += 'L';
                if (e.piece.flags & Script::Piece::GONE) r += 'G';
                break;
            case Script::Kind::AGREED: r += std::format("agreed:{}", e.number); break;
            case Script::Kind::LOST: r += "lost"; break;
            case Script::Kind::REACHED: r += std::format("reached:{}", e.number); break;
            case Script::Kind::LEAD: r += std::format("lead:{}", e.number); break;
            default: r += '?';
        }
    }
    return r;
}

}

TEST_CASE("copies: which entries a database is given, and which it needs", "[sql][copies]")
{
    using enum copies_impl::Piece::Flags;
    constexpr uint8_t F = FIRST, L = LAST, FL = FIRST | LAST, G = GONE;
    Script log;
    auto f = feed();
    const auto give = [&] { f.look(); must(f.give(5, log, ~uint64_t{0})); return heard(f); };
    const auto on_disk = [&](uint64_t term, uint64_t number) { f.to->told({term, number}, {term, number}); f.look(); };
    SECTION("those of others, and its own parts only") {
        log.add(1, {});
        log.add(1, {{1, FL}, {8, F, 6}});
        log.add(1, {{8, L, 6}});
        log.add(1, {{2, F}, {2, 0}, {9, FL, 7}});
        CHECK(give() == "1/1FL 1/2F 1/2 reached:1");
        CHECK(f.needs() == 1);
        CHECK(give() == "");
        log.add(1, {{2, L}, {3, FL}});
        log.add(2, {{4, FL}});
        CHECK(give() == "1/2L 1/3FL 2/4FL reached:2");
        on_disk(1, 1);
        CHECK(f.needs() == 3);
        on_disk(1, 2);
        CHECK(f.needs() == 4);
        on_disk(1, 3);
        CHECK(f.needs() == 5);
        on_disk(2, 4);
        CHECK(f.needs() == 6);
    }
    SECTION("what is shown and not on the disk") {
        for (uint64_t i = 1; i < 6; i++) log.add(1, {{i, FL}});
        CHECK(give() == "1/1FL 1/2FL 1/3FL 1/4FL 1/5FL reached:1");
        CHECK(f.shown() == 0);
        f.to->told({1, 3}, {1, 1});
        f.look();
        CHECK(f.shown() == 3);
        CHECK(f.needs() == 1);              // the log is not to lose the entries of the second and the third
        f.to->told({1, 5}, {1, 1});
        f.look();
        CHECK(f.shown() == 5);
        CHECK(f.needs() == 1);
        CHECK(f.on_disk == SWMRPlace{1, 1});
        f.to->told({1, 5}, {1, 5});
        f.look();
        CHECK(f.shown() == 5);
        CHECK(f.needs() == 5);
        // Two in one entry, of which one is shown.
        log.add(1, {{6, FL}, {7, FL}});
        CHECK(give() == "1/6FL 1/7FL");
        CHECK(f.shown() == 5);
        f.to->told({1, 6}, {1, 5});
        f.look();
        CHECK(f.shown() == 5);
        CHECK(f.needs() == 5);
        f.led = 1;                          // and its leader may have shown some of it
        f.to->about_to_show(1, 6);
        CHECK(f.may_show(100) == 6);
    }
    SECTION("those that it has hold nothing") {
        for (uint64_t i = 1; i < 6; i++) log.add(1, {{i, FL}});
        f.has({}, {1, 3});
        CHECK(give() == "1/1FL 1/2FL 1/3FL 1/4FL 1/5FL reached:1");
        CHECK(f.needs() == 3);
    }
    SECTION("one that is gone, and one that has no end") {
        log.add(1, {{1, F}});
        log.add(1, {{1, G}});
        CHECK(give() == "1/1F 1/1G reached:1");
        CHECK(f.needs() == 2);
        log.add(1, {{1, F}});
        log.add(2, {{1, FL}});
        CHECK(give() == "1/1F 2/1FL reached:2");
        CHECK(f.needs() == 3);
    }
    SECTION("nothing past a statement on databases that is not done") {
        log.add(1, {{1, FL}});
        log.entries.push_back({{}, 1, false, true});
        log.add(1, {{2, FL}});
        log.statements_done = 0;
        CHECK(give() == "1/1FL");
        CHECK(give() == "");
        log.statements_done = 2;
        CHECK(give() == "1/2FL reached:1");
    }
    SECTION("the lead, and an entry of another leader") {
        log.add(1, {{1, FL}});
        log.leads = 2;
        CHECK(give() == "1/1FL reached:1 lead:2");
        log.add(2, {{2, FL}, {3, F}}, true);
        log.add(2, {{3, L}, {4, FL}}, true);
        CHECK(give() == "agreed:4");
        log.add(3, {{5, F}});
        log.add(3, {{5, L}});
        log.leads = 0;
        CHECK(give() == "lost 3/5F 3/5L reached:3");
        CHECK(f.led == 0);
        CHECK(f.needs() == 0);
    }
    SECTION("the lead is lost with a transaction that is whole, and with one that is not") {
        log.leads = 1;
        CHECK(give() == "lead:1");
        log.add(1, {{1, FL}}, true);
        CHECK(give() == "agreed:1");
        log.leads = 0;
        CHECK(give() == "lost reached:1");
        log.leads = 2;
        CHECK(give() == "lead:2");
        log.add(2, {{2, F}}, true);
        log.add(2, {{2, 0}}, true);
        CHECK(give() == "");
        log.leads = 0;
        for (auto& e: log.entries) e.own = false;
        log.add(3, {{2, L}});
        CHECK(give() == "lost 2/2F 2/2 3/2L reached:3");
    }
    SECTION("the lead is lost and here again before anybody looks") {
        log.leads = 1;
        CHECK(give() == "lead:1");
        log.leads = 3;
        log.add(3, {});
        CHECK(give() == "lost reached:3 lead:3");
        CHECK(f.led == 3);
    }
    SECTION("it wants to be given all again, and leads") {
        log.add(1, {{1, FL}});
        log.add(1, {{2, FL}});
        on_disk(1, 1);
        log.leads = 2;
        CHECK(give() == "1/1FL 1/2FL reached:1 lead:2");
        f.to->once_more();
        CHECK(give() == "1/2FL lead:2");
    }
    SECTION("no more than it has room for") {
        f = feed(300);
        for (uint64_t i = 1; i < 5; i++) log.add(1, {{i, FL}});
        log.leads = 2;
        std::string all;
        int times = 0;
        while (f.led != 2 && times < 10) {
            all += give() + ' ';
            times++;
        }
        CHECK(all == "1/1FL 1/2FL 1/3FL 1/4FL reached:1 lead:2 ");
        CHECK(times > 1);
    }
}

TEST_CASE("copies: whose pieces are in the next entry", "[sql][copies]")
{
    using namespace copies_impl;
    std::map<uint32_t, Feed> all;
    const auto put = [&](uint32_t oid, uint64_t number, uint64_t term = 2) {
        Piece p{{term, number}, 0, Raw(1000)};
        CHECK(all.at(oid).to->send(p, false));
    };
    for (uint32_t oid: {1, 2, 3}) {
        all[oid] = feed();
        all[oid].led = 2;
    }
    uint32_t next = 0;
    const auto taken = [&](size_t most) {
        std::string r;
        for (const auto& [oid, p]: waiting(all, next, 2, most)) r += std::format("{}:{} ", oid, p.place.number);
        return r;
    };
    for (uint64_t i = 1; i <= 4; i++) for (uint32_t oid: {1, 2}) put(oid, i);
    put(3, 1);
    // One that has more than an entry's bytes does not hold the others.
    CHECK(taken(2000) == "1:1 1:2 ");
    CHECK(taken(2000) == "2:1 2:2 ");
    CHECK(taken(2000) == "3:1 1:3 ");
    CHECK(taken(2000) == "2:3 2:4 ");
    CHECK(taken(5000) == "1:4 ");
    CHECK(taken(5000) == "");
    for (auto& [oid, f]: all) CHECK(f.to->piece_bytes == 0);

    // Those of a lead that is over are nobody's.
    put(1, 5, 1);
    put(1, 5);
    put(2, 5);
    all[2].led = 0;
    CHECK(taken(5000) == "1:5 ");
    CHECK(all[2].to->pieces.empty());

    // A transaction of two databases: after what the other one gave before, and both or none.
    all[2].led = 2;
    const auto both = [&](uint64_t number, uint32_t other, uint64_t its) {
        Piece p{{2, number}, 0, Raw(1000)};
        p.with = std::make_shared<Piece::With>(other, Piece{{2, its}, 0, Raw(1000)});
        CHECK(all.at(1).to->send(p, false));
    };
    next = 0;
    both(6, 2, 7);
    put(2, 6);
    CHECK(taken(9000) == "2:6 ");
    CHECK(taken(9000) == "2:7 1:6 ");
    both(7, 2, 8);
    all[2].led = 0;
    CHECK(taken(9000) == "");
    CHECK(taken(9000) == "");
    CHECK(all[1].to->pieces.empty());
    for (auto& [oid, f]: all) CHECK(f.to->piece_bytes == 0);
}

TEST_CASE("copies: a database applies what the group gives it", "[sql][copies]")
{
    using Kind = Alone::Kind;
    using Piece = Alone::Piece;
    const Dir d = made({A}, "");
    const auto all = transactions(d, 1);
    const auto rows = [](Alone& a) { return ask(*a.db, "select count(*) from t"); };
    const auto first = [](Piece p) { p.flags = Piece::FIRST; return p; };
    SECTION("all of it, one after the other") {
        Alone a(d);
        for (const auto& t: all) for (const auto& p: t) a.give(p);
        CHECK(a.stopped == "");
        CHECK(rows(a) == "32");
        CHECK(a.shown() == "1/3");
        CHECK(until([&] { return a.on_disk() == "1/3"; }));
        // Once more: it has them.
        for (const auto& t: all) for (const auto& p: t) a.give(p);
        CHECK(a.stopped == "");
        CHECK(rows(a) == "32");
    }
    SECTION("while its point waits") {
        // The first point is at once; the ones after it in an hour.
        Alone a(d, 3600s, true, 3600s);
        a.give(all[0][0]);
        a.give(all[1][0]);
        a.give(all[2][0]);
        CHECK(a.copy->status().number == 2);
        CHECK(a.copy->status().shown == 1);
        a.say(Kind::LEAD, 2);                   // that one shows it
        CHECK(a.copy->status().leads);
        CHECK(rows(a) == "2");
        CHECK(a.shown() == "1/2");
        CHECK(a.on_disk() == "0/0");            // the log is to keep both
        a.stop();
        CHECK(a.on_disk() == "1/2");            // the last thing that it does
    }
    SECTION("much that is new is not left for later") {
        Alone a(d, 0ms, true, 3600s);
        a.say(Kind::LEAD, 1);
        const auto runs = [&](const std::string& text, uint64_t number) {
            fibers::fiber f([&] { CHECK(tried(*a.db, text) == "ok"); });
            REQUIRE(until([&] { return std::ranges::any_of(a.sent(), [](const Piece& p) { return p.flags & Piece::LAST; }); }));
            a.say(Kind::AGREED, number);
            (void)f.join();
        };
        runs("insert into t values (1, 'one')", 1);
        pass(30ms);
        CHECK(a.on_disk() == "0/0");
        runs("insert into t select i, repeat('x', 3500) from generate_series(2, 22000) i", 2);
        CHECK(until([&] { return a.on_disk() == "1/2"; }));
        CHECK(storage(*a.db).bytes_since_point() < (1u << 20));
    }
    SECTION("what is on the disk is not told before it is seen") {
        Alone a(d, 3600s, true, 2ms);
        a.give(all[0][0]);
        CHECK(until([&] { return a.on_disk() == "1/1"; }));
        a.give(all[1][0]);
        REQUIRE(until([&] { return storage(*a.db).on_disk_place() == SWMRPlace{1, 2}; }));
        pass(20ms);
        CHECK(rows(a) == "1");
        CHECK(a.shown() == "1/1");
        CHECK(a.on_disk() == "1/1");
        a.say(Kind::LEAD, 2);
        CHECK(rows(a) == "2");
        CHECK(a.shown() == "1/2");
        CHECK(a.on_disk() == "1/2");
    }
    SECTION("a transaction that is gone, and another one with its number") {
        Alone a(d);
        a.give(all[0][0]);
        a.give(all[1][0]);
        const bool told = GENERATE(true, false);
        a.give(all[2][0]);
        if (told) {
            a.give({{1, 3}, Piece::GONE, {}});
            // Nobody holds the writer of it.
            CHECK_FALSE(storage(*a.db).writers_busy());
            a.give(all[2][1]);                  // a piece of it, where the entries are given again
            CHECK(a.stopped == "");
        }
        for (const auto& p: all[2]) a.give(p);
        CHECK(a.stopped == "");
        CHECK(rows(a) == "32");
    }
    SECTION("a number that is left out") {
        Alone a(d);
        a.give(all[1][0]);
        CHECK(a.stopped.find("transaction 2 comes after 0") != std::string::npos);
        {
            const std::lock_guard guard(a.channel->lock);
            CHECK(a.channel->stopped == a.stopped);
        }
        // Nothing more is applied, and it leads no more.
        a.say(Kind::LEAD, 5);
        CHECK_FALSE(a.copy->status().leads);
        CHECK(a.channel->give({.kind = Kind::PIECE, .piece = all[0][0]}));
        CHECK(rows(a) == "0");
        CHECK(a.copy->status().stopped == a.stopped);
    }
    SECTION("the end of one whose beginning did not come") {
        Alone a(d);
        a.give(all[0][0]);
        a.give(all[1][0]);
        a.give(all[2].back());
        CHECK(a.stopped.find("without its beginning") != std::string::npos);
    }
    SECTION("another transaction with a number that it has") {
        Alone a(d);
        a.give(all[0][0]);
        Piece other = all[0][0];
        other.place.term = 2;
        a.give(first(other));                   // not its end yet
        CHECK(a.stopped == "");
        a.give(other);
        CHECK(a.stopped.find("transaction 1 is one of term 1 here, and the group has one of term 2") != std::string::npos);
    }
    SECTION("another transaction with a number that it has, in the middle of one") {
        Alone a(d);
        a.give(all[0][0]);
        a.give(all[1][0]);
        a.give(all[2][0]);
        CHECK(storage(*a.db).writers_busy());
        Piece other = all[1][0];
        other.place.term = 2;
        a.give(other);
        CHECK(a.stopped != "");
        CHECK_FALSE(storage(*a.db).writers_busy());
    }
    SECTION("a damaged piece in the middle of one") {
        Alone a(d);
        a.give(all[0][0]);
        a.give(all[1][0]);
        a.give(all[2][0]);
        Piece bad = all[2][1];
        bad.bytes.assign(bad.bytes.size(), 0xFF);
        a.give(bad);
        CHECK(a.stopped != "");
        CHECK_FALSE(storage(*a.db).writers_busy());
        CHECK(rows(a) == "2");
    }
    SECTION("the lead comes in the middle of one, and goes again") {
        Alone a(d);
        a.give(all[0][0]);
        a.give(all[1][0]);
        a.give(all[2][0]);
        a.say(Kind::LEAD, 2);
        CHECK(a.copy->status().leads);
        fibers::fiber f([&] { CHECK(tried(*a.db, "insert into t values (50, 'mine')") == "40003"); });
        REQUIRE(until([&] { const std::lock_guard guard(a.channel->lock); return !a.channel->pieces.empty(); }));
        const auto mine = a.sent();
        REQUIRE(mine.size() == 1);
        CHECK(mine[0].place == SWMRPlace{2, 3});
        CHECK(mine[0].flags == (Piece::FIRST | Piece::LAST));
        a.say(Kind::LOST);
        (void)f.join();
        CHECK(rows(a) == "2");
        for (const auto& p: all[2]) a.give(p);
        CHECK(a.stopped == "");
        CHECK(rows(a) == "32");
    }
    SECTION("it stops while it leads") {
        Alone a(d);
        a.say(Kind::LEAD, 1);
        std::string one;
        fibers::fiber f([&] { one = tried(*a.db, "insert into t values (1, 'one')"); });
        REQUIRE(until([&] { const std::lock_guard guard(a.channel->lock); return !a.channel->pieces.empty(); }));
        a.give(all[2].back());
        CHECK(a.stopped != "");
        REQUIRE(until([&] { return !one.empty(); }));
        CHECK(one == "40003");
        CHECK(tried(*a.db, "insert into t values (2, 'two')") == "25006");
        (void)f.join();
    }
    SECTION("the lead comes again before the COMMITs of the last one have ended") {
        // The first one makes a point, and the second learns from the way back that it is confirmed.
        Alone a(d);
        a.say(Kind::LEAD, 1);
        std::vector<Database> sessions;
        for (int i = 0; i < 3; i++) sessions.push_back(a.db->session());
        std::string told[3];
        std::vector<fibers::fiber> all;
        for (size_t i = 0; i < 3; i++) {
            all.emplace_back([&, i] { told[i] = tried(sessions[i], std::format("insert into t values ({}, 'r')", i)); });
            REQUIRE(until([&] { const std::lock_guard guard(a.channel->lock); return a.channel->pieces.size() == i + 1; }));
            pass(20ms);
        }
        CHECK(a.channel->give({.kind = Kind::AGREED, .number = 2}));
        CHECK(a.channel->give({.kind = Kind::LOST}));
        CHECK(a.channel->give({.kind = Kind::LEAD, .number = 3}));
        a.settle();
        for (auto& f: all) (void)f.join();
        CHECK(told[0] == "ok");
        CHECK(told[1] == "ok");
        CHECK(told[2] == "40003");
        CHECK(a.stopped == "");
        CHECK(until([&] { return a.copy->status().leads; }, 2s));
        CHECK(ask(*a.db, "select id from t order by id") == "0; 1");
    }
    SECTION("it ends while it leads") {
        // Nothing is told to it after that.
        Alone a(d);
        a.say(Kind::LEAD, 1);
        a.stop();
        must(storage(*a.db).lead(2));
        fibers::fiber f([&] { CHECK(tried(*a.db, "insert into t values (1, 'one')") == "ok"); });
        pass(5ms);
        storage(*a.db).agreed(1);
        (void)f.join();
        CHECK(a.sent().empty());
    }
    SECTION("the lead is lost, and what was agreed on before that stays") {
        // If the first point has both, it is of no use when the second one is taken back. Another one is due then, though no commit comes.
        const bool point_has_both = GENERATE(false, true);
        CAPTURE(point_has_both);
        Alone a(d, 0ms, true, point_has_both ? 300ms : 5ms);
        a.say(Kind::LEAD, 1);
        std::string one, two;
        fibers::fiber f([&] { one = tried(*a.db, "insert into t values (1, 'one')"); });
        REQUIRE(until([&] { const std::lock_guard guard(a.channel->lock); return !a.channel->pieces.empty(); }));
        Database other = a.db->session();
        fibers::fiber g([&] { two = tried(other, "insert into t values (2, 'two')"); });
        REQUIRE(until([&] { const std::lock_guard guard(a.channel->lock); return a.channel->pieces.size() == 2; }));
        CHECK(a.channel->give({.kind = Kind::AGREED, .number = 1}));
        if (point_has_both) {
            CHECK(until([&] { return a.shown() == "1/1"; }));
            pass(600ms);
        }
        CHECK(a.channel->give({.kind = Kind::LOST}));
        a.settle();
        (void)f.join();
        (void)g.join();
        CHECK(one == "ok");
        CHECK(two == "40003");
        CHECK(ask(*a.db, "select * from t") == "1,one");
        CHECK(a.shown() == "1/1");
        CHECK(until([&] { return a.on_disk() == "1/1"; }));
    }
}

TEST_CASE("copies: a transaction that is rolled back is told as gone, if any of it was told", "[sql][copies]")
{
    using Kind = Alone::Kind;
    using Piece = Alone::Piece;
    Alone a(made({A}, ""));
    a.say(Kind::LEAD, 1);
    CHECK(tried(*a.db, "begin; insert into t values (1, 'small'); rollback") == "ok");
    CHECK(a.sent().empty());
    for (int i = 0; i < 2; i++) {
        CHECK(tried(*a.db, "begin; insert into t select i, repeat('x', 100) from generate_series(1, 50) i; rollback") == "ok");
        const auto all = a.sent();
        REQUIRE(all.size() > 2);
        CHECK(all.front().flags == Piece::FIRST);
        CHECK(all[1].flags == 0);
        CHECK(all.back().flags == Piece::GONE);
        for (const auto& p: all) CHECK(p.place == SWMRPlace{1, 1});
    }
    const auto commits = [&](uint64_t number, const std::string& text) {
        fibers::fiber f([&] { CHECK(tried(*a.db, text) == "ok"); });
        REQUIRE(until([&] { const std::lock_guard guard(a.channel->lock); return !a.channel->pieces.empty() && a.channel->pieces.back().flags & Piece::LAST; }));
        auto all = a.sent();
        a.say(Kind::AGREED, number);
        (void)f.join();
        CHECK(all.front().flags & Piece::FIRST);
        for (size_t i = 1; i < all.size(); i++) CHECK_FALSE(all[i].flags & Piece::FIRST);
        return all.size();
    };
    CHECK(commits(1, "insert into t values (1, 'small')") == 1);
    CHECK(commits(2, "insert into t select 1 + i, repeat('x', 100) from generate_series(1, 50) i") > 2);
    CHECK(tried(*a.db, "begin; insert into t values (100, 'small'); rollback") == "ok");
    CHECK(a.sent().empty());
    CHECK(commits(3, "insert into t values (100, 'small')") == 1);
}

TEST_CASE("copies: a database that is closed while it leads", "[sql][copies]")
{
    // The group's thread leads on meanwhile, and answers for this database: it has to know of all that a COMMIT returned for.
    const Dir d = made({A}, "");
    Alone a(d);
    a.say(Alone::Kind::LEAD, 1);
    const auto shows = [&] { const std::lock_guard guard(a.channel->lock); return a.channel->shows; };
    const auto commits = [&](int id, std::string& result) {
        fibers::fiber f([&a, &result, id] { result = tried(*a.db, std::format("insert into t values ({}, 'r')", id)); });
        REQUIRE(until([&] { const std::lock_guard guard(a.channel->lock); return !a.channel->pieces.empty() && a.channel->pieces.back().flags & Alone::Piece::LAST; }));
        (void)a.sent();
        return f;
    };
    std::string first, second;
    auto one = commits(1, first);
    a.say(Alone::Kind::AGREED, 1);
    (void)one.join();
    CHECK(first == "ok");
    CHECK(shows() == 1);
    auto two = commits(2, second);
    CHECK(shows() == 1);
    uint64_t then = 0;
    a.lost = [&] { then = shows(); };
    CHECK(a.channel->give({.kind = Alone::Kind::AGREED, .number = 2}));
    a.stop();
    (void)two.join();
    CHECK(second == "ok");
    CHECK(then >= 2);           // before any COMMIT finds out that the lead is over
}

TEST_CASE("copies: a database whose last commit nobody has confirmed", "[sql][copies]")
{
    using Kind = Alone::Kind;
    const Dir d = made({A}, "");
    const auto all = transactions(d, 1);
    // One that was killed when the third had not been confirmed.
    std::optional<Dir> killed;
    {
        Alone a(d);
        a.give(all[0][0]);
        a.give(all[1][0]);
        a.say(Kind::LEAD, 2);
        fibers::fiber f([&] { CHECK(tried(*a.db, "insert into t values (50, 'mine')") == "40003"); });
        REQUIRE(until([&] { return a.copy->status().number == 3; }));
        pass(20ms);                             // its point is there
        killed.emplace(a.dir);
        a.say(Kind::LOST);
        (void)f.join();
    }
    Alone a(*killed, 0ms, false);
    pass(5ms);
    REQUIRE(a.copy->status().doubt);
    REQUIRE(a.copy->status().number == 3);
    CHECK(a.on_disk() == "");                   // the group is not to count on it
    SECTION("it is confirmed") {
        for (int i = 0; i < 2; i++) a.give(all[size_t(i)][0]);
        CHECK(a.copy->status().doubt);
        a.give({{2, 3}, 0, {1}});               // not its end
        CHECK(a.copy->status().doubt);
        a.give({{2, 3}, Alone::Piece::LAST, {1}});
        CHECK_FALSE(a.copy->status().doubt);
        CHECK_FALSE(a.again());
        CHECK(a.on_disk() == "2/3");
        CHECK(ask(*a.db, "select id from t order by id") == "1; 2; 50");
    }
    SECTION("another server gets its file") {
        const std::string path = (killed->path / "copy").string();
        a.channel->ask_copy(path);
        REQUIRE(until([&] { const std::lock_guard guard(a.channel->lock); return a.channel->copied.has_value(); }));
        const auto c = *a.channel->copied;
        CHECK(c.failed == "");
        CHECK(a.copy->status().doubt);
        Database there = must(Copies::open_database(path));
        CHECK(ask(there, "select id from t order by id") == "1; 2");
        CHECK(storage(there).last_place() == SWMRPlace{1, 2});
        CHECK(c.place == SWMRPlace{1, 2});      // what the other server is told that it has
    }
    SECTION("it never will be") {
        a.say(Kind::REACHED, 2);                // of its own term: nobody knows yet
        CHECK(a.copy->status().doubt);
        a.give(all[0][0]);
        CHECK(a.copy->status().doubt);
        // What comes after the answer was given for a database that had the commit.
        CHECK(a.channel->give({.kind = Kind::REACHED, .number = 3}));
        CHECK(a.channel->give({.kind = Kind::LEAD, .number = 3}));
        a.settle();
        CHECK_FALSE(a.copy->status().doubt);
        CHECK_FALSE(a.copy->status().leads);
        CHECK(a.again());
        for (const auto& t: all) for (const auto& p: t) a.give(p);
        a.say(Kind::REACHED, 3);
        CHECK(a.stopped == "");
        CHECK(ask(*a.db, "select count(*), max(id) from t") == "32,32");
    }
}

TEST_CASE("copies: what one server commits all have", "[sql][copies]")
{
    Group g(3, {A, B}, "insert into t values (0, 'before')");
    Server& s = g.led(A);
    REQUIRE(until([&] { return s.leads(B); }));
    CHECK(tried(s.db(A), "insert into t select i, 'r' || i from generate_series(1, 100) i") == "ok");
    CHECK(tried(s.db(A), "create table u (a int, b text); create index on u (b)") == "ok");
    CHECK(tried(s.db(A), "insert into u select i, random()::text from generate_series(1, 50) i") == "ok");
    CHECK(tried(s.db(B), "update t set s = 'after'") == "ok");
    CHECK(tried(s.db(A), "begin; delete from t; rollback") == "ok");
    g.same(A);
    g.same(B);
    for (auto& x: g.servers) {
        CHECK(ask(x->db(A), "select count(*) from t") == "101");
        CHECK(ask(x->db(A), "select count(distinct b) from u") == "50");
        CHECK(ask(x->db(B), "select s from t") == "after");
        if (x.get() == &s) continue;
        auto r = x->db(A).exec("insert into t values (1000, 'x')");
        REQUIRE_FALSE(r);
        CHECK(state(r.error()) == "25006");
        INFO(to_string(r.error()));
        CHECK(to_string(r.error()).find(std::format("host{}", s.id)) != std::string::npos);
    }
}

TEST_CASE("copies: a leader that is cut off commits nothing, and has what the others did", "[sql][copies]")
{
    Group g(3, {A}, "");
    Server& old = g.led(A);
    CHECK(tried(old.db(A), "insert into t values (1, 'one')") == "ok");
    CHECK(tried(old.db(A), "create table u (a int)") == "ok");
    g.net.cut(old.id);
    Running lost(old, A, "insert into t values (2, 'lost')"), waits(old, A, "insert into t values (3, 'as well')");
    Server* now = nullptr;
    now = &g.another(A, old);
    CHECK(tried(now->db(A), "insert into t values (2, 'other')") == "ok");
    REQUIRE(lost.ends());
    REQUIRE(waits.ends());
    CHECK(lost.result == "40003");
    CHECK(tried(now->db(A), "insert into u values (7)") == "ok");
    CHECK((waits.result == "40003" || waits.result == "25006"));
    g.net.heal();
    g.same(A);
    for (auto& x: g.servers) CHECK(ask(x->db(A), "select * from t, u order by id") == "1,one,7; 2,other,7");
}

// RL14 (docs/replica-reads-design.md): it does not know yet that another one leads, and says that it does.
TEST_CASE("copies: a leader that is cut off shows nothing old", "[sql][copies]")
{
    Group g(3, {A}, "");
    int old_leads = 0, refused = 0;
    for (int n = 1; n <= 60 && old_leads < 5; n++) {
        CAPTURE(n);
        Server& old = g.led(A);
        CHECK(ask(old.db(A), "select count(*) from t") == std::to_string(n - 1));
        g.net.cut(old.id);
        Server* now = nullptr;
        REQUIRE(until([&] {
            for (auto& s: g.servers) if (s.get() != &old && s->leads(A)) now = s.get();
            return now;
        }));
        REQUIRE(tried(now->db(A), std::format("insert into t values ({}, 'x')", n)) == "ok");
        if (old.leads(A)) {
            old_leads++;
            auto s = must(old.db(A).prepare("select count(*) from t"));
            if (auto r = s.step(); !r) {
                CHECK(state(r.error()) == "40001");
                refused++;
                // The next statement is a follower's.
                CHECK_FALSE(old.leads(A));
                CHECK(ask(old.db(A), "select count(*) from t") == std::to_string(n - 1));
            }
            else CHECK(format(s.column(0)) == std::to_string(n));
        }
        g.net.heal();
        g.same(A);
    }
    CHECK(old_leads >= 3);
    CHECK(refused > 0);
}

TEST_CASE("copies: a place in the log is waited for", "[sql][copies]")
{
    Group g(3, {A, B}, "");
    Server& l = g.led(A);
    REQUIRE(until([&] { return l.leads(B); }));
    Server& f = *g.servers[l.id % 3];
    Database& there = f.db(A);
    REQUIRE(tried(l.db(A), "insert into t values (1, 'x')") == "ok");
    const std::string first = ask(l.db(A), "select pg_current_wal_lsn()");
    CHECK(ask(there, "wait for lsn '" + first + "'") == "success");
    CHECK(ask(there, "select count(*) from t") == "1");
    CHECK(ask(there, "select pg_last_wal_replay_lsn() >= '" + first + "', pg_last_wal_receive_lsn() >= pg_last_wal_replay_lsn()") == "t,t");
    CHECK(ask(l.db(A), "select pg_last_wal_replay_lsn() is null, pg_last_wal_receive_lsn() is null") == "t,t");
    // On the leader too. And what another database gets moves the place of this one.
    CHECK(ask(l.db(A), "wait for lsn '" + first + "'") == "success");
    REQUIRE(tried(l.db(B), "insert into t values (1, 'x')") == "ok");
    const std::string second = ask(l.db(B), "select pg_current_wal_lsn()");
    CHECK(ask(l.db(A), "select pg_wal_lsn_diff('" + second + "', '" + first + "') > 0, pg_wal_lsn_diff('" + first + "', '" + second + "') < 0") == "t,t");
    CHECK(ask(there, "wait for lsn '" + second + "' with (timeout '10s')") == "success");

    // One that a server is cut off from.
    CHECK(state(there.exec("select pg_current_wal_lsn()").error()) == "55000");
    g.net.cut(f.id);
    REQUIRE(tried(l.db(A), "insert into t values (2, 'x')") == "ok");
    const std::string third = ask(l.db(A), "select pg_current_wal_lsn()");
    CHECK(ask(there, "wait for lsn '" + third + "' with (timeout 50, no_throw)") == "timeout");
    CHECK(tried(there, "wait for lsn '" + third + "' with (timeout '50ms')") == "57014");
    CHECK(tried(there, "set statement_timeout = 50; wait for lsn '" + third + "'") == "57014");
    CHECK(tried(there, "reset statement_timeout") == "ok");
    CHECK(ask(there, "select count(*) from t") == "1");
    fibers::fiber heals([&] { pass(200ms); g.net.heal(); });
    CHECK(ask(there, "wait for lsn '" + third + "'") == "success");
    CHECK(ask(there, "select count(*) from t") == "2");
    (void)heals.join();

    // What can't be asked for.
    const auto last = "wait for lsn '" + third + "'";
    CHECK(tried(there, "wait for lsn 'x'") == "22P02");
    CHECK(tried(there, last + " with (mode 'standby_flush')") == "0A000");
    CHECK(tried(there, last + " with (mode 'else')") == "22023");
    CHECK(tried(there, last + " with (timeout 'soon')") == "22023");
    CHECK(tried(there, last + " with (timeout 1, timeout 2)") == "42601");
    CHECK(tried(there, last + " with (hurry)") == "42601");
    CHECK(ask(there, last + " with (mode standby_replay, no_throw false)") == "success");
    CHECK(tried(there, "begin; " + last) == "25001");
    CHECK(tried(there, "rollback") == "ok");
    CHECK(ask(there, "select count(*) from t") == "2");
}

TEST_CASE("copies: a server that follows reads what is as fresh as on the one that leads", "[sql][copies]")
{
    Group g(3, {A, B}, "");
    Server& l = g.led(A);
    Server& f = *g.servers[l.id % 3];
    Database own = f.db(A).session();
    CHECK(ask(own, "show follower_reads") == "old");
    CHECK(tried(own, "set follower_reads = never") == "22023");
    REQUIRE(tried(own, "set follower_reads = fresh") == "ok");
    // Each statement and each transaction, whatever the one before it did.
    for (int i = 1; i <= 100; i++) {
        REQUIRE(tried(l.db(A), std::format("insert into t values ({}, 'x')", i)) == "ok");
        const std::string n = std::to_string(i);
        if (i % 3 == 0) CHECK(ask(own, "select count(*) from t") == n);
        else if (i % 3 == 1) {
            REQUIRE(tried(own, "begin") == "ok");
            CHECK(ask(own, "select count(*) from t") == n);
            REQUIRE(tried(own, "commit") == "ok");
        }
    }
    // A relation that this server hears of now, as a statement names it; and one that is nowhere.
    for (int i = 0; i < 20; i++) {
        REQUIRE(tried(l.db(A), std::format("create table u{} as select {} as a", i, i)) == "ok");
        CHECK(ask(own, std::format("select a from u{}", i)) == std::to_string(i));
        REQUIRE(tried(l.db(A), std::format("alter table u{} rename column a to b", i)) == "ok");
        CHECK(ask(own, std::format("select b from u{}", i)) == std::to_string(i));
    }
    CHECK(tried(own, "select * from nowhere") == "42P01");
    // Many at once share a question.
    {
        std::vector<fibers::fiber> all;
        size_t right = 0;
        for (int k = 0; k < 20; k++) {
            all.emplace_back([&, k] {
                Database db = f.db(A).session(), writer = l.db(A).session();
                REQUIRE(tried(db, "set follower_reads = fresh") == "ok");
                for (int i = 0; i < 20; i++) {
                    const int id = 1000 + k * 100 + i;
                    REQUIRE(tried(writer, std::format("insert into t values ({}, 'x')", id)) == "ok");
                    right += ask(db, std::format("select count(*) from t where id = {}", id)) == "1";
                }
            });
        }
        for (auto& x: all) (void)x.join();
        CHECK(right == 400);
    }
    // Where it is led nobody is asked; a write is one as ever.
    {
        Database there = l.db(A).session();
        REQUIRE(tried(there, "set follower_reads = fresh; insert into t values (5000, 'x')") == "ok");
        CHECK(ask(there, "select count(*) from t where id = 5000") == "1");
    }
    CHECK(tried(own, "insert into t values (5001, 'x')") == "25006");

    // Nobody answers: as long as it thinks that somebody leads, the statement's own timeout; then an error of its own.
    g.net.cut(f.id);
    REQUIRE(tried(l.db(A), "insert into t values (6000, 'x')") == "ok");
    REQUIRE(tried(own, "set statement_timeout = 40") == "ok");
    CHECK(tried(own, "select count(*) from t") == "57014");
    REQUIRE(tried(own, "set statement_timeout = 0") == "ok");
    CHECK(tried(own, "select count(*) from t") == "57P03");
    CHECK(tried(own, "begin") == "57P03");
    CHECK(ask(own, "show follower_reads") == "fresh");
    CHECK(ask(f.db(A), "select count(*) from t where id = 6000") == "0");
    REQUIRE(tried(own, "set follower_reads = old") == "ok");
    CHECK(ask(own, "select count(*) from t where id = 6000") == "0");
    REQUIRE(tried(own, "set follower_reads = fresh") == "ok");
    g.net.heal();
    CHECK(until([&] { auto r = tried(own, "select 1"); return r == "ok"; }));
    CHECK(ask(own, "select count(*) from t where id = 6000") == "1");
}

TEST_CASE("copies: a session that writes nothing for a while loses its transaction with the lead", "[sql][copies]")
{
    Group g(3, {A}, "");
    Server& old = g.led(A);
    Database db = old.db(A).session();
    CHECK(tried(db, "begin; insert into t values (1, 'open')") == "ok");
    old.dbs.at(A).idle = &db;
    g.net.cut(old.id);
    Server* now = nullptr;
    now = &g.another(A, old);
    CHECK(tried(now->db(A), "insert into t values (1, 'other')") == "ok");
    g.net.heal();
    g.same(A);
    CHECK(ask(db, "select * from t") == "1,other");
    CHECK(tried(db, "insert into t values (2, 'x')") == "25006");
}

TEST_CASE("copies: a large transaction goes in pieces", "[sql][copies]")
{
    Group g(3, {A, B}, "", 1, [](Copies::Settings& s) {
        s.piece_bytes = 2000;
        s.queue_bytes = 5000;
        s.entry_bytes = 3000;
        s.open_bytes = 20000;
    });
    Server& s = g.led(A);
    REQUIRE(until([&] { return s.leads(B); }));
    const std::string rows = "insert into t select i, repeat('x', 100) from generate_series(1, 5000) i";
    SECTION("it is committed, and small ones of another database meanwhile") {
        Running large(s, A, rows);
        int n = 0;
        while (large.result.empty()) CHECK(tried(s.db(B), std::format("insert into t values ({}, 'small')", n++)) == "ok");
        CHECK(large.result == "ok");
        CHECK(n > 30);                          // several hundred
        g.same(A);
        g.same(B);
        CHECK(ask(g.servers[0]->db(A), "select count(*) from t") == "5000");
    }
    SECTION("it is rolled back") {
        CHECK(tried(s.db(A), "begin; " + rows + "; rollback") == "ok");
        CHECK(tried(s.db(A), "insert into t values (1, 'next')") == "ok");
        g.same(A);
        // Nobody holds the log because of it.
        CHECK(until([&] { return std::ranges::all_of(g.servers, [](auto& x) {
            const auto st = x->dbs.at(A).copy->status();
            return st.number == 2 || st.number == 1;
        }); }));
        for (auto& x: g.servers) CHECK(ask(x->db(A), "select * from t") == "1,next");
    }
    SECTION("the lead is lost in the middle of it") {
        Running large(s, A, rows);
        pass(20ms);
        g.net.cut(s.id);
        REQUIRE(large.ends());
        CHECK((large.result == "40001" || large.result == "40003" || large.result == "25006"));
        Server* now = nullptr;
        now = &g.another(A, s);
        CHECK(tried(now->db(A), "insert into t values (1, 'next')") == "ok");
        g.net.heal();
        g.same(A);
        for (auto& x: g.servers) CHECK(ask(x->db(A), "select * from t") == "1,next");
    }
}

TEST_CASE("copies: servers that stop and start again", "[sql][copies]")
{
    Group g(3, {A, B}, "");
    CHECK(tried(g.led(A).db(A), "insert into t values (1, 'one')") == "ok");
    SECTION("all of them") {
        const bool killed = GENERATE(false, true);
        for (int round = 2; round < 6; round++) {
            for (auto& s: g.servers) killed ? s->kill() : s->stop();
            for (auto& s: g.servers) must(s->open());
            CHECK(tried(g.led(A).db(A), std::format("insert into t values ({}, 'r')", round)) == "ok");
            CHECK(tried(g.led(B).db(B), std::format("insert into t values ({}, 'r')", round)) == "ok");
        }
        g.same(A);
        g.same(B);
        CHECK(ask(g.servers[0]->db(A), "select count(*) from t") == "5");
    }
    SECTION("one that has not heard of much") {
        Server& s = g.led(A);
        Server& away = *g.servers[s.id == 1 ? 1 : 0];
        away.kill();
        for (int i = 2; i < 200; i++) CHECK(tried(g.led(A).db(A), std::format("insert into t values ({}, 'r')", i)) == "ok");
        must(away.open());
        g.same(A);
        CHECK(ask(away.db(A), "select count(*) from t") == "199");
    }
    SECTION("a leader with a commit that nobody else has") {
        Server& s = g.led(A);
        g.net.cut(s.id);
        {
            Running lost(s, A, "insert into t values (2, 'lost')");
            pass(30ms);
            CHECK(lost.result == "");
            s.kill();
        }
        CHECK(tried(g.led(A).db(A), "insert into t values (2, 'other')") == "ok");
        g.net.heal();
        must(s.open());
        g.same(A);
        CHECK(ask(s.db(A), "select * from t order by id") == "1,one; 2,other");
    }
}

TEST_CASE("copies: what a directory has to have", "[sql][copies]")
{
    Net net(1);
    const Dir d = made({A}, "");
    Server s(net, 1, 1, d, {A});
    must(s.open());
    REQUIRE(until([&] { return s.leads(A); }));
    CHECK(tried(s.db(A), "insert into t values (1, 'alone')") == "ok");
    s.stop();
    const auto why = [&] { auto r = s.open(); return r ? std::string() : to_string(r.error()); };
    const fs::path log = s.dir.path / "group.log", state = s.dir.path / "group.state";
    SECTION("its log") {
        fs::remove(log);
        CHECK(why().find("does not know what it has promised") != std::string::npos);
    }
    SECTION("its state") {
        fs::remove(state);
        CHECK(why().find("group.state is gone") != std::string::npos);
    }
    SECTION("a start that was cut short goes on") {
        fs::rename(log, log.string() + ".new");
        CHECK(why() == "");
        REQUIRE(until([&] { return s.leads(A); }));
        CHECK(ask(s.db(A), "select * from t") == "1,alone");
    }
    SECTION("its databases") {
        fs::copy_file(d.file(A), s.dir.file(A), fs::copy_options::overwrite_existing);
        CHECK(why().find("had those up to 1") != std::string::npos);
    }
    SECTION("the way to the others") {
        auto r = Copies::open({.self = 1, .servers = {{1, {"a", 1}}, {2, {"b", 1}}}, .directory = s.dir.path.string()});
        REQUIRE_FALSE(r);
        CHECK(to_string(r.error()).find("a group of 2 servers needs links") != std::string::npos);
    }
}

TEST_CASE("copies: the state's file says that the last commit is confirmed", "[sql][copies]")
{
    // The log is not asked for it: nobody needs the entry any more.
    Net net(1);
    Server s(net, 1, 1, made({A}, ""), {A});
    must(s.open());
    for (int i = 1; i < 4; i++) {
        REQUIRE(until([&] { return s.leads(A); }));
        CHECK(tried(s.db(A), std::format("insert into t values ({}, 'r')", i)) == "ok");
        REQUIRE(until([&] {
            const auto k = *must(copies_impl::read_kept((s.dir.path / "group.state").string()));
            return k.state.index == s.copies->status().confirmed && k.databases.at(A).on_disk.number == uint64_t(i);
        }));
        s.kill();
        must(s.open());
        CHECK_FALSE(s.dbs.at(A).copy->status().doubt);
    }
    REQUIRE(until([&] { return s.leads(A); }));
    CHECK(ask(s.db(A), "select count(*) from t") == "3");
}

TEST_CASE("copies: a database that is another one stops, and no other does", "[sql][copies]")
{
    Group g(3, {A, B}, "create table u (a int)", 1, [](Copies::Settings& s) {
        if (s.self != 3) return;
        s.asks = false;
        // It gives another RID to the next row.
        Database db = must(Database::open((fs::path(s.directory) / "5.mdb").string(), StoreKind::oltp));
        if (ask(db, "select count(*) from u") == "0") must(db.exec("insert into u values (100)"));
    });
    Server& bad = *g.servers[2];
    g.make_lead(A, *g.servers[0]);
    CHECK(tried(g.servers[0]->db(A), "insert into u values (1)") == "ok");
    const bool stops = until([&] { return !bad.dbs.at(A).stopped.empty(); });
    if (!stops) UNSCOPED_INFO(g.tell(A));
    REQUIRE(stops);
    INFO(bad.dbs.at(A).stopped);
    CHECK(bad.dbs.at(B).stopped.empty());
    CHECK(tried(g.led(B).db(B), "insert into t values (1, 'one')") == "ok");
    REQUIRE(until([&] { return ask(bad.db(B), "select count(*) from t") == "1"; }));
    // The log does not wait for it.
    CHECK(until([&] { return must(copies_impl::read_kept((bad.dir.path / "group.state").string()))->state.index == bad.copies->status().confirmed; }));
    // It never leads: nobody has more than it, and the only other one that is there can't lead alone.
    const auto never = [&] {
        Server& other = g.led(B);
        CHECK(&other != &bad);
        g.net.cut(other.id);
        for (int i = 0; i < 600; i++) {
            pass();
            if (bad.leads(A) || bad.leads(B)) return false;
        }
        g.net.heal();
        return true;
    };
    CHECK(never());
    // It knows that after a start too.
    bad.stop();
    bad.dbs.clear();
    must(bad.open());
    CHECK_FALSE(bad.dbs.at(A).copy->status().stopped.empty());
    CHECK(until([&] { return bad.copies->status().leader != 0; }));
    CHECK(never());
    CHECK(tried(g.led(B).db(B), "insert into t values (2, 'two')") == "ok");
    g.same(B);

    // The group's leader for a moment, since it alone has an entry that the third one lacks: no database hears of that.
    bad.stop();
    bad.later = {A, B};
    must(bad.open());
    Server& other = g.led(B);
    Server& third = other.id == 1 ? *g.servers[1] : *g.servers[0];
    g.net.cut(third.id);
    const uint64_t before = bad.copies->status().confirmed;
    CHECK(tried(other.db(B), "insert into t values (3, 'three')") == "ok");
    REQUIRE(until([&] { return bad.copies->status().confirmed > before; }));
    g.net.cut(other.id);
    g.net.heal();
    g.net.cut(other.id);
    REQUIRE(until([&] { return third.leads(B); }));
    auto& channel = *CopyAccess::of(*bad.dbs.at(B).copy).to;
    {
        const std::lock_guard guard(channel.lock);
        CHECK(std::ranges::none_of(channel.events, [](const auto& e) { return e.kind == copies_impl::Event::Kind::LEAD; }));
        CHECK(std::ranges::any_of(channel.events, [](const auto& e) { return e.kind == copies_impl::Event::Kind::LEADER && e.text.empty(); }));
    }
    g.net.heal();
    for (auto& [oid, o]: bad.dbs) o.runs = fibers::fiber([c = o.copy] { c->run(); });
    g.same(B);
}

TEST_CASE("copies: the group's log fails on the leader", "[sql][copies]")
{
    std::map<uint64_t, Disk> disks;
    Group g(3, {A}, "", 1, [&](Copies::Settings& s) { s.device = disks[s.self].device(); });
    Server& s = g.led(A);
    CHECK(tried(s.db(A), "insert into t values (1, 'one')") == "ok");
    disks[s.id].fails = true;
    const auto said = [&] { CHECK(until([&] { return s.copies->status().trouble.find("the disk is gone") != std::string::npos; })); };
    SECTION("under a statement on databases") {
        const auto r = s.copies->confirm({.what = DatabaseStatement::What::RENAME, .oid = A, .name = "x"});
        REQUIRE_FALSE(r);
        CHECK(sqlstate(r.error()) == "40003");
        said();
    }
    SECTION("under a COMMIT") {
        Running lost(s, A, "insert into t values (2, 'lost')");
        REQUIRE(lost.ends());
        CHECK(lost.result == "40003");
    }
    said();
    Server* now = nullptr;
    now = &g.another(A, s);
    CHECK(tried(now->db(A), "insert into t values (3, 'three')") == "ok");
    CHECK(ask(s.db(A), "select * from t").starts_with("1,one"));
    disks[s.id].fails = false;
    g.same(A);
    CHECK(s.copies->status().trouble == "");
    CHECK(ask(s.db(A), "select id from t where id <> 2 order by id") == "1; 3");
}

TEST_CASE("copies: the last word of a leader that hears nobody", "[sql][copies]")
{
    // The others get the end of its transaction, and it never learns that.
    Group g(3, {A}, "", 1, [](Copies::Settings& s) { s.piece_bytes = 2000; });
    Server& s = g.led(A);
    CHECK(tried(s.db(A), "insert into t values (0, 'zero')") == "ok");
    std::optional<Database> db(s.db(A).session());
    CHECK(tried(*db, "begin; insert into t select i, repeat('x', 100) from generate_series(1, 200) i") == "ok");
    REQUIRE(until([&] { const auto st = s.copies->status(); return st.confirmed >= 3 && st.confirmed == st.last; }));
    pass(20ms);
    g.net.deafen(s.id);
    CHECK(tried(*db, "commit") == "40003");
    Server* now = nullptr;
    now = &g.another(A, s);
    CHECK(ask(now->db(A), "select count(*) from t") == "201");
    CHECK(tried(now->db(A), "insert into t values (1000, 'later')") == "ok");
    g.net.heal();
    g.same(A);
    CHECK(ask(s.db(A), "select count(*) from t") == "202");
}

TEST_CASE("copies: a leader whose disk stands still while another one leads", "[sql][copies]")
{
    std::map<uint64_t, Disk> disks;
    Group g(3, {A, B}, "", 1, [&](Copies::Settings& s) { s.device = disks[s.self].device(); });
    for (int round = 0; round < 5; round++) {
        INFO("round " << round);
        Server& s = g.led(A);
        REQUIRE(until([&] { return s.leads(B); }));
        CHECK(tried(s.db(A), std::format("insert into t values ({}, 'before')", round * 100)) == "ok");
        disks[s.id].stalls = true;
        Server* now = nullptr;
        {
            Running lost(s, A, std::format("insert into t values ({}, 'lost')", round * 100 + 1));
            now = &g.another(A, s);
            // As many entries as it will find at once when it wakes up.
            for (int i = 2; i < 12; i++) CHECK(tried(now->db(A), std::format("insert into t values ({}, 'after')", round * 100 + i)) == "ok");
            disks[s.id].stalls = false;
            REQUIRE(lost.ends());
        }
        g.same(A);
        g.same(B);
        const std::string n = ask(now->db(A), "select count(*) from t");
        CHECK((n == std::to_string((round + 1) * 11) || n == std::to_string((round + 1) * 11 + 1)));
        CHECK(tried(g.led(A).db(A), std::format("delete from t where id = {}", round * 100 + 1)) == "ok");
    }
}

TEST_CASE("copies: a leader that begins with a commit that is in no log", "[sql][copies]")
{
    // The first server asks to lead long before the others do.
    std::map<uint64_t, Disk> disks;
    const auto with = [&](Copies::Settings& s) {
        s.device = disks[s.self].device();
        if (s.self != 1) s.tick = 80ms;
    };
    Group g(3, {A}, "", 1, with);
    Server& s = *g.servers[0];
    g.make_lead(A, s);
    CHECK(tried(s.db(A), "insert into t values (1, 'one')") == "ok");
    g.net.cut(1);
    disks[1].stalls = true;
    {
        // The store has it, in a point, and the log could not take it.
        Database db = s.db(A).session();
        fibers::fiber f([&] { CHECK(tried(db, "insert into t values (2, 'nowhere')") == "40003"); });
        REQUIRE(until([&] { return s.dbs.at(A).copy->status().number == 2; }));
        REQUIRE(until([&] { return !storage(s.db(A)).point_lags(); }));
        disks[1].fails = true;
        disks[1].stalls = false;
        s.kill();
        (void)f.join();
    }
    disks[1].fails = false;
    g.net.heal();
    for (size_t i: {1, 2}) g.servers[i]->kill();
    for (auto& x: g.servers) must(x->open());
    REQUIRE(s.dbs.at(A).copy->status().doubt);
    g.make_lead(A, s);
    CHECK(ask(s.db(A), "select * from t") == "1,one");
    CHECK(tried(s.db(A), "insert into t values (3, 'three')") == "ok");
    g.same(A);
    for (auto& x: g.servers) CHECK(ask(x->db(A), "select id from t order by id") == "1; 3");
}

TEST_CASE("copies: what was not sent when the lead was lost is not sent in the next one", "[sql][copies]")
{
    Group g(3, {A}, "", 1, [&](Copies::Settings& s) { if (s.self != 1) s.tick = 80ms; });
    Server& s = *g.servers[0];
    for (int round = 0; round < 3; round++) {
        INFO("round " << round);
        g.make_lead(A, s);
        CHECK(tried(s.db(A), std::format("insert into t values ({}, 'before')", round * 10)) == "ok");
        // One that reads while there is no leader is refused before it writes.
        CHECK(tried(s.db(A), std::format("begin; insert into t values ({}, 'too late')", round * 10 + 1)) == "ok");
        for (auto& x: g.servers) g.net.cut(x->id);
        // The database's thread does not hear that the group has no leader.
        for (int i = 0; s.copies->status().leader == 1 && i < 5000; i++) std::this_thread::sleep_for(1ms);
        REQUIRE(s.copies->status().leader != 1);
        CHECK(tried(s.db(A), "commit") == "40003");
        g.net.heal();
        g.make_lead(A, s);
        CHECK(tried(s.db(A), std::format("insert into t values ({}, 'after')", round * 10 + 2)) == "ok");
        g.same(A);
    }
    CHECK(ask(g.servers[1]->db(A), "select id from t order by id") == "0; 2; 10; 12; 20; 22");
}

TEST_CASE("copies: a database that takes nothing holds no other one, nor the memory", "[sql][copies]")
{
    const auto with = [](Copies::Settings& s) {
        s.queue_bytes = 20000;
        s.piece_bytes = 2000;
        s.entry_bytes = 4000;
    };
    Group g(3, {A, B}, "", 1, with);
    Server& s = g.led(A);
    REQUIRE(until([&] { return s.leads(B); }));
    Server& slow = *g.servers[s.id == 1 ? 1 : 0];
    slow.stop();
    slow.later = {B};
    must(slow.open());
    CHECK(tried(s.db(B), "insert into t select i, repeat('x', 100) from generate_series(1, 2000) i") == "ok");
    CHECK(tried(s.db(A), "insert into t values (1, 'one')") == "ok");
    REQUIRE(until([&] { return ask(slow.db(A), "select count(*) from t") == "1"; }));
    auto& channel = *CopyAccess::of(*slow.dbs.at(B).copy).to;
    {
        const std::lock_guard guard(channel.lock);
        CHECK(channel.event_bytes > 15000);
        CHECK(channel.event_bytes < 30000);
    }
    slow.dbs.at(B).runs = fibers::fiber([c = slow.dbs.at(B).copy] { c->run(); });
    g.same(B);
}

TEST_CASE("copies: a large transaction and a group that confirms nothing", "[sql][copies]")
{
    Group g(3, {A}, "", 1, [](Copies::Settings& s) {
        s.piece_bytes = 1000;
        s.queue_bytes = 5000;
        s.entry_bytes = 1000;
        s.open_bytes = 10000;
        s.tick = 100ms;
    });
    Server& s = g.led(A);
    CHECK(tried(s.db(A), "insert into t values (0, 'zero')") == "ok");
    for (auto& x: g.servers) if (x.get() != &s) g.net.cut(x->id);
    Running large(s, A, "insert into t select i, repeat('x', 100) from generate_series(1, 5000) i");
    uint64_t most = 0;
    while (large.result.empty()) {
        const auto st = s.copies->status();
        most = std::max(most, st.last - st.confirmed);
        pass();
    }
    CHECK(large.result != "ok");
    CHECK(most > 5);
    CHECK(most < 20);
}

TEST_CASE("copies: the state's file goes on with the databases", "[sql][copies]")
{
    Group g(3, {A, B}, "");
    Server& s = g.led(A);
    REQUIRE(until([&] { return s.leads(B); }));
    const auto kept = [&](Server& x) { return *must(copies_impl::read_kept((x.dir.path / "group.state").string())); };
    for (int i = 1; i <= 20; i++) CHECK(tried(s.db(A), std::format("insert into t values ({}, 'r')", i)) == "ok");
    CHECK(tried(s.db(B), "insert into t values (1, 'r')") == "ok");
    for (auto& x: g.servers) {
        INFO("server " << x->id);
        CHECK(until([&] {
            const auto k = kept(*x);
            return k.state.index == x->copies->status().confirmed && k.databases.at(A).on_disk.number == 20 && k.databases.at(B).on_disk.number == 1;
        }));
    }
    CHECK(std::ranges::all_of(g.servers, [](auto& x) { return x->copies->status().kept == 1; }));
    // One that is gone holds nothing.
    CHECK(tried(s.db(A), "begin; insert into t select 1000 + i, repeat('x', 1000) from generate_series(1, 2000) i; rollback") == "ok");
    for (auto& x: g.servers) {
        INFO("server " << x->id);
        CHECK(until([&] { return kept(*x).state.index > 23 && kept(*x).state.index == x->copies->status().confirmed; }, 5s));
    }
    // Not past the beginning of a transaction that is not finished.
    Database db = s.db(A).session();
    CHECK(tried(db, "begin; insert into t select 1000 + i, repeat('x', 1000) from generate_series(1, 2000) i") == "ok");
    for (int i = 2; i <= 20; i++) CHECK(tried(s.db(B), std::format("insert into t values ({}, 'r')", i)) == "ok");
    for (auto& x: g.servers) {
        INFO("server " << x->id);
        CHECK(until([&] { return kept(*x).databases.at(B).on_disk.number == 20; }));
        CHECK(kept(*x).state.index + 10 < x->copies->status().confirmed);
    }
    CHECK(tried(db, "commit") == "ok");
    for (auto& x: g.servers) {
        INFO("server " << x->id);
        CHECK(until([&] { return kept(*x).state.index == x->copies->status().confirmed; }));
    }
    g.same(A);
}

TEST_CASE("copies: the log loses its beginning when all databases have it", "[sql][copies]")
{
    Group g(3, {A, B}, "", 1, [](Copies::Settings& s) { s.keep = 5; });
    Server& s = g.led(A);
    REQUIRE(until([&] { return s.leads(B); }));
    CHECK(tried(s.db(B), "insert into t values (1, 'r')") == "ok");
    int next = 1;
    REQUIRE(until([&] {
        CHECK(tried(s.db(A), std::format("insert into t values ({}, 'r')", next++)) == "ok");
        return std::ranges::all_of(g.servers, [](auto& x) { const auto st = x->copies->status(); return st.kept > 20 && st.kept <= st.confirmed; });
    }));
    for (auto& x: g.servers) x->kill();
    for (auto& x: g.servers) must(x->open());
    g.same(A);
    CHECK(ask(g.servers[0]->db(A), "select count(*) from t") == std::to_string(next - 1));
}

namespace {
// Till server `s` has taken a state since it had `had`.
void took(Group& g, Server& s, int had)
{
    const bool did = until([&] { return s.states > had && !s.closing; });
    if (!did) UNSCOPED_INFO(g.tell(A));
    REQUIRE(did);
}
}

TEST_CASE("copies: a server that was away for too long gets the databases", "[sql][copies]")
{
    Group g(3, {A, B}, "", 1, [](Copies::Settings& s) { s.keep = 5; });
    Server& away = *g.servers[2];
    g.make_lead(A, *g.servers[0]);
    CHECK(tried(g.led(B).db(B), "insert into t values (1, 'r')") == "ok");
    g.same(A);
    g.same(B);
    // A crash leaves it there.
    must(away.db(B).checkpoint());
    REQUIRE(until([&] { return must(copies_impl::read_kept((away.dir.path / "group.state").string()))->databases.at(B).on_disk.number == 1; }));
    away.kill();
    int next = 1;
    const auto writes = [&](int n) { for (int i = 0; i < n; i++) CHECK(tried(g.led(A).db(A), std::format("insert into t values ({}, repeat('r', 1000))", next++)) == "ok"); };
    CHECK(tried(g.led(A).db(A), "create table u (a int)") == "ok");
    writes(60);
    // The others have no more what it lacks.
    REQUIRE(until([&] {
        writes(1);
        return g.servers[0]->copies->status().kept > 20 && g.servers[1]->copies->status().kept > 20;
    }));
    SECTION("one of them has nothing new, and goes on") {
        must(away.open());
        took(g, away, 0);
        CHECK(away.stayed.contains(B));
    }
    SECTION("both have something new, and more comes meanwhile") {
        CHECK(tried(g.led(B).db(B), "insert into t values (2, 'r')") == "ok");
        writes(60);
        must(away.open());
        while (!away.states) writes(1);
        took(g, away, 0);
        CHECK(away.stayed.empty());
    }
    SECTION("it goes away once more when the files are there and not in their places") {
        away.holds = true;
        must(away.open());
        REQUIRE(until([&] { return away.states == 1; }));
        away.kill();
        away.holds = false;
        CHECK(fs::exists(away.dir.path / "incoming" / "list"));
        must(away.open());
        CHECK_FALSE(fs::exists(away.dir.path / "incoming"));
    }
    writes(5);
    g.same(A);
    g.same(B);
    // It is a server like the others.
    const int had = away.states;
    away.kill();
    must(away.open());
    g.make_lead(A, away);
    writes(5);
    g.same(A);
    CHECK(away.states == had);
}

TEST_CASE("copies: a server that asked for a state and is gone holds nobody up", "[sql][copies]")
{
    Group g(5, {A, B}, "", 1, [](Copies::Settings& s) { s.keep = 5; });
    Server& lead = *g.servers[0];
    Server& gone = *g.servers[3];
    Server& other = *g.servers[4];
    g.make_lead(A, lead);
    int next = 1;
    const auto writes = [&](int n) { for (int i = 0; i < n; i++) CHECK(tried(g.led(A).db(A), std::format("insert into t values ({}, 'r')", next++)) == "ok"); };
    const auto goes_on = [&] {
        const auto had = lead.copies->status().kept;
        return until([&] { writes(1); return lead.copies->status().kept > had + 20; });
    };
    writes(1);
    g.same(A);
    gone.kill();
    other.kill();
    REQUIRE(goes_on());
    // It asks, and is gone before it has the state. The leader's log would grow for ever, and another one would get none.
    const auto outgoing = lead.dir.path / "outgoing";
    must(gone.open());
    REQUIRE(until([&] { return fs::exists(outgoing); }));
    gone.kill();
    CHECK(goes_on());
    CHECK(until([&] { return !fs::exists(outgoing); }));
    must(other.open());
    took(g, other, 0);
    CHECK(goes_on());
    must(gone.open());
    took(g, gone, 0);
    g.same(A);
}

TEST_CASE("copies: a database that is gone or differs comes from the server that leads", "[sql][copies]")
{
    Group g(3, {A, B}, "create table u (a int)");
    Server& bad = *g.servers[2];
    g.make_lead(A, *g.servers[0]);
    for (int i = 1; i < 20; i++) for (const uint32_t oid: {A, B}) CHECK(tried(g.led(oid).db(oid), std::format("insert into t values ({}, 'r')", i)) == "ok");
    g.same(A);
    g.same(B);
    SECTION("its file is gone") {
        bad.stop();
        fs::remove(bad.dir.file(A));
        must(bad.open());
    }
    SECTION("it is another one while the server runs") {
        bad.stop();
        {
            Database db = must(Database::open(bad.dir.file(A), StoreKind::oltp));
            must(db.exec("insert into u values (100)"));
        }
        must(bad.open());
        CHECK(tried(g.led(A).db(A), "insert into u values (1)") == "ok");
    }
    took(g, bad, 0);
    CHECK(bad.stayed == std::set<uint32_t>{B});
    CHECK(tried(g.led(A).db(A), "insert into t values (100, 'after')") == "ok");
    CHECK(tried(g.led(B).db(B), "insert into t values (100, 'after')") == "ok");
    g.same(A);
    g.same(B);
    CHECK(ask(bad.db(A), "select count(*) from t") == "20");
    g.make_lead(A, bad);
    CHECK(tried(bad.db(A), "insert into u values (2)") == "ok");
    g.same(A);
}

TEST_CASE("copies: a database whose disk failed is opened again, and no server sends it", "[sql][copies]")
{
    const bool system = GENERATE(false, true);
    Group g(3, system ? std::vector<uint32_t>{System, A} : std::vector<uint32_t>{A, B}, "", 5);
    const uint32_t sick = system ? uint32_t(System) : A;
    std::map<int, std::string> told;
    int next = 1;
    const auto write = [&](int n) {
        for (; n; n--) {
            Server& l = g.led(A);
            told[next] = tried(l.db(A), std::format("insert into t values ({}, 'x')", next));
            next++;
        }
    };
    write(10);
    for (int i = 0; i < 12; i++) {
        Server& l = g.led(sick);
        Server& bad = i % 2 ? l : *g.servers[l.id % 3];
        INFO("round " << i << ", server " << bad.id << (i % 2 ? " led" : " followed"));
        {
            // A commit that is on its way when the disk goes.
            std::optional<Running> last;
            if (!system && i % 2) {
                last.emplace(bad, A, std::format("insert into t values ({}, 'late')", next));
                for (int k = i; k; k--) fibers::this_fiber::yield();
            }
            bad.sicken(sick);
            if (last) {
                REQUIRE(last->ends());
                told[next++] = last->result;
            }
        }
        if (i % 2) g.another(sick, bad);
        if (i % 3 == 0) write(20);              // the others go on
        pass(30ms);
        // With the system database the others lose their sessions of it, as msqld does it.
        if (system) {
            Server::One& o = bad.dbs.at(A);
            o.copy->stop();
            (void)o.runs.join();
            o.copy.reset();
            o.db.reset();
        }
        REQUIRE(bad.heal(sick));
        if (system) {
            Server::One& o = bad.dbs.at(A);
            o.db.emplace(must(Copies::open_database(bad.dir.file(A))));
            must(o.db->set_cluster(bad.db(System)));
            o.copy = must(bad.copies->attach_again(A, *o.db, bad.hooks(o)));
            must(bad.copies->opened_again(A, o.copy));
            bad.places(o);
            o.runs = fibers::fiber([c = o.copy] { c->run(); });
        }
        write(3);
        g.same(sick);
        g.same(A);
    }
    for (auto& s: g.servers) CHECK(s->states == 0);
    // All three may lead again.
    for (auto& s: g.servers) g.make_lead(sick, *s);
    write(1);
    g.same(A);
    for (const auto& [id, what]: told) {
        INFO("transaction " << id << " was told " << what);
        const auto there = ask(g.servers[0]->db(A), std::format("select count(*) from t where id = {}", id));
        if (what == "ok") CHECK(there == "1");
        else if (what != "40003" && what != "58030") CHECK(there == "0");
    }
}

TEST_CASE("copies: a database that can't be opened again is asked of the server that leads", "[sql][copies]")
{
    Group g(3, {A, B}, "", 6);
    CHECK(tried(g.led(A).db(A), "insert into t values (1, 'x')") == "ok");
    g.same(A);
    Server& bad = *g.servers[g.led(A).id % 3];
    SECTION("whoever runs it says so") {
        bad.sicken(A);
        pass(100ms);
        CHECK(bad.states == 0);
        bad.copies->give_up(A, "the file is damaged");
    }
    SECTION("its file has less than it had") {
        Dir old(bad.dir);
        bad.stop();
        old = Dir(bad.dir);
        must(bad.open());
        for (int i = 2; i < 30; i++) CHECK(tried(g.led(A).db(A), std::format("insert into t values ({}, 'x')", i)) == "ok");
        g.same(A);
        REQUIRE(until([&] { return bad.copies->status().kept; }));
        pass(200ms);
        bad.sicken(A);
        pass(50ms);
        CHECK_FALSE(bad.heal(A, [&] { fs::copy_file(old.file(A), bad.dir.file(A), fs::copy_options::overwrite_existing); }));
        bad.copies->give_up(A, "it has less than it had");
    }
    SECTION("the log has no more what it lacks") {
        for (auto& s: g.servers) {
            s->stop();
            s->with = [](Copies::Settings& x) { x.keep = 5, x.keep_bytes = 2000; };
            must(s->open());
        }
        g.led(A);
        bad.sicken(A);
        for (int i = 2; i < 60; i++) CHECK(tried(g.led(A).db(A), std::format("insert into t values ({}, repeat('y', 500))", i)) == "ok");
    }
    const bool came = until([&] { return bad.states && bad.sound(A); });
    INFO("states: " << bad.states << "\n" << g.tell(A));
    REQUIRE(came);
    CHECK(tried(g.led(A).db(A), "insert into t values (100, 'after')") == "ok");
    g.same(A);
    g.same(B);
}

namespace {
// Rows with a text that is found in the file, and the text spoiled there. Whoever reads them on another thread meets it: nothing is in that one's memory.
constexpr std::string_view Needle = "a needle in the file";

void needles(Group& g, uint32_t oid)
{
    CHECK(tried(g.led(oid).db(oid), std::format("insert into t select i, '{}' from generate_series(1000, 1400) i", Needle)) == "ok");
    g.same(oid);
}

std::string read_elsewhere(Server& s, uint32_t oid)
{
    std::string r;
    s.busy++;
    std::atomic<bool> done{false};
    std::thread reads([&] {
        {
            Database db = s.db(oid).session();
            r = tried(db, "select count(*) from t where s like 'x%'");
        }
        Database::close_thread_reads();
        done = true;
    });
    while (!done) pass();
    reads.join();
    s.busy--;
    return r;
}

void spoil(Server& s, uint32_t oid)
{
    REQUIRE(until([&] { const auto st = s.dbs.at(oid).copy->status(); return st.shown == st.number; }));
    must(s.db(oid).checkpoint());
    std::fstream f(s.dir.file(oid), std::ios::in | std::ios::out | std::ios::binary);
    std::string bytes(std::istreambuf_iterator<char>(f), {});
    f.clear();
    int found = 0;
    for (size_t at = bytes.find(Needle); at != bytes.npos; at = bytes.find(Needle, at + 1), found++) {
        f.seekp(std::streamoff(at));
        f.put('A');
    }
    f.close();
    REQUIRE(found > 100);
    CHECK(read_elsewhere(s, oid) == "XX001");
}
}

TEST_CASE("copies: a server with a damaged block gives up the lead and gets the database anew", "[sql][copies]")
{
    const uint32_t which = GENERATE(A, uint32_t(System));
    Group g(3, which == System ? std::vector<uint32_t>{System, A, B} : std::vector<uint32_t>{A, B}, "", 11);
    needles(g, A);
    for (const uint32_t oid: g.oids) g.same(oid);
    const bool leads = GENERATE(true, false);
    Server& bad = leads ? g.led(A) : *g.servers[g.led(A).id % 3];
    INFO("the system database: " << (which == System) << ", it leads: " << leads);
    const uint64_t term = bad.copies->status().term;
    int next = 1;
    if (which == System) {
        // No row of it is easily found: as if one of its readers had said so.
        must(bad.db(System).checkpoint());
        CopyAccess::of(*bad.dbs.at(System).copy).st().meet_damage("a block of the roles");
    }
    else spoil(bad, A);
    // Till the copy is here it goes on, and the others too.
    bool stopped = false, led_by_other = false;
    const bool came = until([&] {
        if (!bad.closing && !bad.states) stopped |= !bad.dbs.at(which).stopped.empty();
        if (Server* l = g.leader(A)) {
            led_by_other |= l != &bad;
            const auto r = tried(l->db(A), std::format("insert into t values ({}, 'x')", next));
            if (r == "ok") next++;
            else if (r == "40003") next = 500;
        }
        return bad.states == 1 && !bad.closing;
    });
    INFO(g.tell(A));
    REQUIRE(came);
    CHECK_FALSE(stopped);
    CHECK(led_by_other);
    if (which == A) CHECK(bad.stayed == std::set<uint32_t>{B});
    if (!leads) CHECK(g.led(A).copies->status().term == term);           // nobody had to lead anew
    CHECK(tried(g.led(A).db(A), "insert into t values (900, 'after')") == "ok");
    for (const uint32_t oid: g.oids) g.same(oid);
    CHECK(read_elsewhere(bad, A) == "ok");
    CHECK(bad.dbs.at(which).copy->status().damaged.empty());
    CHECK(ask(bad.db(A), "select count(*) from t where id >= 1000") == "401");
    pass(300ms);
    for (auto& s: g.servers) CHECK(s->states == (s.get() == &bad));
    g.make_lead(A, bad);
    CHECK(tried(bad.db(A), "insert into t values (901, 'led')") == "ok");
    g.same(A);
}

namespace {
// A change that nobody else hears of. The server is stopped and started again for it.
void change_secretly(Server& s, uint32_t oid, const std::string& what)
{
    s.kill();
    {
        SWMRPlace place;
        {
            Database db = must(Copies::open_database(s.dir.file(oid)));
            auto& st = storage(db);
            if (st.place_before()) must(st.settle_doubt(true));
            place = st.last_place();
            must(st.checkpoint());
        }
        must(must(Database::open(s.dir.file(oid), StoreKind::oltp)).exec(what));
        Database db = must(Copies::open_database(s.dir.file(oid)));
        CHECK(storage(db).last_place() == place);
    }
    must(s.open());
}
}

// CD4 (docs/copies-compared-design.md).
TEST_CASE("copies: a copy that differs is found and replaced", "[sql][copies][compared]")
{
    const size_t many = GENERATE(3, 2);
    Group g(many, {A, B}, "insert into t select i, 'row ' || i from generate_series(1, 2000) i", 21);
    for (auto& s: g.servers) CHECK(tried(g.led(A).db(A), std::format("insert into t values ({}, 'x')", 10000 + s->id)) == "ok");
    g.same(A);
    const auto compares = [&](uint32_t oid) {
        uint64_t n = 0;
        REQUIRE(until([&] {
            Server* const l = g.leader(oid);
            if (!l || l->closing) return false;
            l->busy++;
            auto r = l->dbs.at(oid).copy->compare(int64_t(Clock::now().time_since_epoch().count() / 1000));
            l->busy--;
            if (r) n = *r;
            return bool(r);
        }));
        return n;
    };
    const auto result = [&](Server& s, uint32_t oid) {
        const auto all = s.copies->status().compared;
        const auto it = all.find(oid);
        return it == all.end() ? Copies::Compared{} : it->second;
    };
    // They are the same, and all know it.
    for (const uint32_t oid: {A, B}) {
        const uint64_t n = compares(oid);
        for (auto& s: g.servers) {
            CHECK(until([&] { const auto r = result(*s, oid); return r.number == n && r.same.size() == many; }));
            CHECK((result(*s, oid).enough && !result(*s, oid).differs && result(*s, oid).others.empty()));
        }
    }
    const bool leads = GENERATE(false, true);
    Server& bad = *g.servers[0];
    INFO(many << " servers, the one that differs leads: " << leads);
    change_secretly(bad, A, "update t set s = 'another row' where id = 77");
    if (leads) g.make_lead(A, bad);
    else if (&g.led(A) == &bad) g.make_lead(A, *g.servers[1]);
    CHECK(tried(g.led(A).db(A), "insert into t values (20000, 'nobody has seen it')") == "ok");
    CHECK(until([&] { return ask(bad.db(A), "select count(*) from t where id = 20000") == "1"; }));
    CHECK(ask(bad.db(A), "select s from t where id = 77") == "another row");
    const uint64_t n = compares(A);
    if (many == 2) {
        // Nobody can say which one is right.
        for (auto& s: g.servers) {
            CHECK(until([&] { const auto r = result(*s, A); return r.number == n && r.others.size() == 1; }));
            CHECK((!result(*s, A).enough && !result(*s, A).differs));
        }
        pass(300ms);
        for (auto& s: g.servers) CHECK((s->states == 0 && s->dbs.at(A).copy->status().damaged.empty()));
        return;
    }
    for (size_t i = 1; i < many; i++) CHECK(until([&] { const auto r = result(*g.servers[i], A); return r.number == n && r.others == std::vector<uint64_t>{1} && r.enough; }));
    const bool came = until([&] { return bad.states == 1 && !bad.closing; });
    INFO(g.tell(A));
    REQUIRE(came);
    CHECK(bad.stayed == std::set<uint32_t>{B});
    CHECK(ask(bad.db(A), "select s from t where id = 77") == "row 77");
    g.same(A);
    const uint64_t last = compares(A);
    for (auto& s: g.servers) {
        CHECK(until([&] { const auto r = result(*s, A); return r.number == last && r.same.size() == many; }));
        CHECK(s->states == (s.get() == &bad));
    }
    g.same(B);
}

TEST_CASE("copies: a server with a damaged block leads on if no other one can", "[sql][copies]")
{
    const auto room = std::make_shared<std::atomic<bool>>(false);
    Group g(3, {A, B}, "", 12, [room](Copies::Settings& s) {
        s.asks = s.self == 1;
        s.can_take = [room](uint64_t) -> Expected<void> { return *room ? Expected<void>{} : make_error(ErrorCode::OUT_OF_SPACE, "no room"); };
    });
    Server& bad = *g.servers[0];
    needles(g, A);
    const auto writes = [&](int id) { return tried(bad.db(A), std::format("insert into t values ({}, 'x')", id)); };
    SECTION("the others have a database that stopped") {
        g.make_lead(A, bad);
        for (int i: {1, 2}) {
            g.servers[size_t(i)]->sicken(B);
            g.servers[size_t(i)]->copies->give_up(B, "a test");
        }
        pass(200ms);
        REQUIRE(until([&] { return bad.leads(A); }));
        const uint64_t term = bad.copies->status().term;
        spoil(bad, A);
        REQUIRE(until([&] { return !bad.dbs.at(A).copy->status().damaged.empty(); }));
        for (int i = 1; i < 50; i++) {
            CHECK(writes(i) == "ok");
            pass(10ms);
        }
        CHECK(bad.copies->status().term == term);
        CHECK(bad.leads(A));
    }
    SECTION("who led is gone, and it waits for a copy for which there is no room") {
        Server& lead = *g.servers[1];
        g.make_lead(A, lead);
        spoil(bad, A);
        REQUIRE(until([&] { return bad.copies->status().waits.contains(A); }));
        CHECK(bad.sound(A));
        g.servers[2]->sicken(B);
        g.servers[2]->copies->give_up(B, "a test");
        pass(200ms);
        lead.kill();
        const bool again = until([&] { return bad.leads(A); });
        INFO(g.tell(A));
        REQUIRE(again);
        CHECK(writes(1) == "ok");
        must(lead.open());
        *room = true;
        // Now one can, and has all.
        REQUIRE(until([&] { return bad.states == 1 && !bad.closing && bad.sound(A); }));
        CHECK(read_elsewhere(bad, A) == "ok");
        CHECK(ask(bad.db(A), "select count(*) from t where id = 1") == "1");
    }
    CHECK(ask(g.led(A).db(A), "select count(*) from t where id >= 1000") == "401");
}

TEST_CASE("copies: how often a database is asked for", "[sql][copies]")
{
    using copies_impl::Asking;
    const Asking::Settings s{10s, 10min, 1h};
    Asking a;
    const auto t0 = Clock::now();
    CHECK(a.next(A, false, s, t0) <= t0);
    CHECK(a.next(A, true, s, t0) <= t0);
    // At once, then after 10 s, twice as long each time, 10 minutes at most.
    auto now = t0;
    for (const auto pause: {10s, 20s, 40s, 80s, 160s, 320s, 600s, 600s}) {
        a.tried(A, false, s, now);
        CHECK(a.next(A, false, s, now) == now + pause);
        now += pause;
    }
    CHECK(a.tries(A, s, now) == 8);
    CHECK(a.next(B, false, s, now) <= now);                 // another one has its own
    // It differs, and none ever came: as any other.
    CHECK(a.next(A, true, s, now) == now);
    a.tried(A, true, s, now);
    CHECK(a.next(A, false, s, now) == now + 600s);
    CHECK(a.next(A, true, s, now) == now + 1h);
    // After an hour without a copy all begins anew.
    CHECK(a.next(A, true, s, now + 1h) <= now + 1h);
    CHECK(a.tries(A, s, now + 1h) == 0);
    a.tried(A, true, s, now + 1h);
    CHECK(a.next(A, false, s, now + 1h) == now + 1h + 10s);
    for (int i = 0; i < 100; i++) a.tried(B, false, s, now);
    CHECK(a.next(B, false, s, now) == now + 600s);
}

TEST_CASE("copies: no copy is asked for while the disk does not take it, and later after pauses", "[sql][copies]")
{
    struct Disk {
        std::atomic<bool> bad{};
        std::atomic<uint64_t> most = ~uint64_t{0};
        std::atomic<int> asked{}, rooms{};
        std::atomic<uint32_t> room_of{};
        std::mutex lock;
        std::vector<Clock::time_point> refused_at;
        std::vector<Clock::time_point> refused()
        {
            const std::lock_guard guard(lock);
            return refused_at;
        }
    };
    const auto disk = std::make_shared<Disk>();
    Group g(3, {A, B}, "", 8, [disk](Copies::Settings& s) {
        if (s.self != 3) return;
        s.copies_first = 200ms, s.copies_most = 400ms, s.copies_calm = 1h;
        s.can_take = [disk](uint64_t bytes) -> Expected<void> {
            disk->asked++;
            if (disk->bad) return make_error(ErrorCode::IO, "the disk is gone");
            if (bytes <= disk->most) return {};
            const std::lock_guard guard(disk->lock);
            disk->refused_at.push_back(Clock::now());
            return make_error(ErrorCode::OUT_OF_SPACE, "there is no room for {} bytes", bytes);
        };
        s.makes_room = [disk](uint32_t oid) {
            disk->room_of = oid;
            disk->rooms++;
            disk->most = ~uint64_t{0};
        };
    });
    Server& bad = *g.servers[2];
    g.make_lead(A, *g.servers[0]);
    for (const uint32_t oid: {A, B}) CHECK(tried(g.led(oid).db(oid), "insert into t values (1, 'x')") == "ok");
    g.same(A);
    g.same(B);
    const auto waits = [&] {
        const auto w = bad.copies->status().waits;
        const auto it = w.find(A);
        return it == w.end() ? Copies::Status::Waits{} : it->second;
    };
    bool removed = false;
    const auto loses = [&] {
        bad.sicken(A);
        bad.copies->give_up(A, "the file is damaged", removed);
    };
    SECTION("the disk is bad") {
        disk->bad = true;
        loses();
        REQUIRE(until([&] { return waits().why.contains("the disk is gone"); }));
        pass(500ms);
        CHECK(disk->asked > 1);
        CHECK(waits().copies == 0);
        CHECK_FALSE(fs::exists(bad.dir.path / "incoming"));
        CHECK_FALSE(fs::exists(g.servers[0]->dir.path / "outgoing"));       // nobody made one
        CHECK(bad.sound(B));
        disk->bad = false;
    }
    SECTION("there is no room, which is known when the first one begins to come") {
        disk->most = 0;
        loses();
        REQUIRE(until([&] { return waits().copies == 1; }));
        CHECK(disk->refused().size() == 1);
        CHECK(waits().next > Clock::now());
        // Its size is known now: no other one begins.
        REQUIRE(until([&] { return disk->refused().size() > 2; }));
        CHECK(disk->refused()[1] - disk->refused()[0] >= 200ms);
        CHECK(waits().copies == 1);
        CHECK(waits().why.contains("there is no room for"));
        CHECK_FALSE(fs::exists(bad.dir.path / "incoming"));
        CHECK(bad.states == 0);
        disk->most = ~uint64_t{0};
    }
    SECTION("the damaged file makes room") {
        disk->most = 0;
        removed = true;
        loses();
        REQUIRE(until([&] { return bad.states == 1; }));
        CHECK(disk->rooms == 1);
        CHECK(disk->room_of == A);
    }
    took(g, bad, 0);
    CHECK(bad.stayed == std::set<uint32_t>{B});
    REQUIRE(until([&] { return bad.sound(A); }));
    CHECK(waits().why.empty());
    CHECK(tried(g.led(A).db(A), "insert into t values (2, 'x')") == "ok");
    g.same(A);
    g.same(B);
    CHECK(bad.states == 1);
}

TEST_CASE("copies: a database that differs again after a copy stays out for a while", "[sql][copies]")
{
    static constexpr auto calm = 1500ms;
    Group g(3, {A, B}, "create table u (a int)", 9, [](Copies::Settings& s) { s.copies_calm = calm; });
    Server& bad = *g.servers[2];
    g.make_lead(A, *g.servers[0]);
    int next = 1;
    std::vector<Clock::time_point> came;
    // It gives another RID to the next row.
    const auto differs = [&] {
        g.same(A);
        bad.sicken(A);
        REQUIRE(bad.heal(A, [&] {
            Database db = must(Database::open(bad.dir.file(A), StoreKind::oltp));
            must(db.exec("insert into u values (100)"));
        }));
        CHECK(tried(g.led(A).db(A), std::format("insert into u values ({})", next++)) == "ok");
        REQUIRE(until([&] { return bad.dbs.at(A).stopped.contains("differs from the one it follows") || bad.states > int(came.size()); }));
    };
    const auto comes = [&] {
        took(g, bad, int(came.size()));
        came.push_back(Clock::now());
        REQUIRE(until([&] { return bad.sound(A); }));
    };
    differs();
    comes();
    differs();
    REQUIRE(until([&] { return bad.copies->status().waits.contains(A); }));
    CHECK(bad.copies->status().waits.at(A).next > Clock::now() + calm / 4);
    pass(calm / 4);
    CHECK(bad.states == 1);
    // The other one goes on, and so does the group.
    CHECK(tried(g.led(B).db(B), "insert into t values (1, 'x')") == "ok");
    g.same(B);
    comes();
    CHECK(came[1] - came[0] >= calm - 200ms);
    CHECK(tried(g.led(A).db(A), std::format("insert into u values ({})", next++)) == "ok");
    g.same(A);
    CHECK(ask(bad.db(A), "select count(*) from u") == std::to_string(next - 1));
}

TEST_CASE("copies: a database that waits for its copy does not keep the others from theirs", "[sql][copies]")
{
    Group g(3, {A, B}, "create table u (a int)", 10, [](Copies::Settings& s) { s.keep = 5, s.copies_calm = 1h, s.copies_first = 1ms; });
    Server& bad = *g.servers[2];
    g.make_lead(A, *g.servers[0]);
    for (int i = 1; i < 3; i++) {
        g.same(A);
        bad.sicken(A);
        REQUIRE(bad.heal(A, [&] {
            Database db = must(Database::open(bad.dir.file(A), StoreKind::oltp));
            must(db.exec("insert into u values (100)"));
        }));
        CHECK(tried(g.led(A).db(A), std::format("insert into u values ({})", i)) == "ok");
        if (i == 1) took(g, bad, 0);
    }
    REQUIRE(until([&] { return bad.copies->status().waits.contains(A); }));
    CHECK(bad.copies->status().waits.at(A).next > Clock::now() + 30min);
    // The log of the others goes on without this server, past what it has.
    g.net.cut(bad.id);
    int next = 1;
    REQUIRE(until([&] {
        CHECK(tried(g.led(B).db(B), std::format("insert into t values ({}, repeat('r', 1000))", next++)) == "ok");
        return g.led(B).copies->status().kept > bad.copies->status().last + 5;
    }));
    CHECK(bad.states == 1);
    g.net.heal();
    took(g, bad, 1);
    g.same(A);
    g.same(B);
}

TEST_CASE("copies: with the system database all others are opened again", "[sql][copies]")
{
    Group g(3, {System, A, B}, "");
    Server& bad = *g.servers[2];
    g.make_lead(A, *g.servers[0]);
    CHECK(tried(g.led(A).db(A), "begin; create role r1; insert into t values (1, 'one'); commit") == "ok");
    g.same(System);
    bad.stop();
    fs::remove(bad.dir.file(System));
    CHECK(tried(g.led(A).db(A), "create role r2") == "ok");
    must(bad.open());
    took(g, bad, 0);
    CHECK(bad.stayed.empty());
    CHECK(tried(g.led(B).db(B), "begin; create role r3; insert into t values (1, 'one'); commit") == "ok");
    for (const uint32_t oid: {System, A, B}) g.same(oid);
    CHECK(ask(bad.db(B), "select string_agg(rolname, ' ' order by rolname) from pg_roles where rolname ~ '^r[0-9]'") == "r1 r2 r3");
}

TEST_CASE("copies: a database that is opened again by a statement goes on in the same term", "[sql][copies]")
{
    Group g(3, {A, B}, "", 7);
    Server& s = g.led(A);
    int next = 1;
    std::map<int, std::string> told;
    // It commits when the statement is confirmed already, as a clock may, and hears no more of it.
    s.before_reopen = [&](Server& x) {
        auto last = std::make_shared<Running>(x, A, std::format("insert into t values ({}, 'late')", next));
        for (int i = next % 4; i; i--) fibers::this_fiber::yield();
        return last;
    };
    s.after_reopen = [&](Running& last) {
        CHECK(last.ends());
        told[next++] = last.result;
    };
    for (int i = 0; i < 40; i++) {
        g.net.bad = i % 3 ? 5 : 0;
        CHECK(tried(s.db(A), std::format("insert into t values ({}, 'x')", next)) == "ok");
        told[next++] = "ok";
        const auto r = s.copies->confirm({.what = DatabaseStatement::What::RENAME, .oid = A, .name = "x"});
        if (!r) break;                  // the lead went: messages are lost
        if (!until([&] { return s.leads(A) || (g.leader(A) && g.leader(A) != &s); })) UNSCOPED_INFO(g.tell(A));
        if (!s.leads(A)) break;
    }
    g.net.bad = 0;
    s.before_reopen = {};
    CHECK(next > 10);
    CHECK(tried(g.led(A).db(A), "insert into t values (0, 'end')") == "ok");
    g.same(A);
    for (const auto& [id, what]: told) {
        INFO("transaction " << id << " was told " << what);
        const auto there = ask(s.db(A), std::format("select count(*) from t where id = {}", id));
        if (what == "ok") CHECK(there == "1");
        else if (what != "40003") CHECK(there == "0");
    }
}

TEST_CASE("copies: statements on databases that contradict earlier ones are refused by all servers alike", "[sql][copies]")
{
    using What = DatabaseStatement::What;
    Group g(3, {A, B}, "", 3);
    Server& s = g.led(A);
    const auto says = [&](DatabaseStatement x) {
        const auto r = s.copies->confirm(std::move(x));
        return r ? std::string("ok") : std::string(sqlstate(r.error()));
    };
    REQUIRE(until([&] { return s.copies->status().settled; }));
    CHECK(says({.what = What::RENAME, .oid = A, .name = "x"}) == "ok");
    CHECK(says({.what = What::RENAME, .oid = B, .name = "x"}) == "42P04");
    CHECK(says({.what = What::RENAME, .oid = A, .name = "x"}) == "ok");
    CHECK(says({.what = What::MAKE, .oid = A, .name = "y"}) == "40001");
    CHECK(says({.what = What::MAKE, .oid = 77, .name = "x"}) == "42P04");
    CHECK(says({.what = What::DROP, .oid = 77}) == "3D000");
    CHECK(says({.what = What::RENAME, .oid = 77, .name = "z"}) == "3D000");
    CHECK(says({.what = What::RENAME, .oid = B, .name = "y"}) == "ok");
    // Nothing has stopped, here or there, also after a start that has the entries once more.
    for (auto& x: g.servers) {
        if (x.get() == &s) continue;
        x->stop();
        must(x->open());
    }
    for (const uint32_t oid: {A, B}) {
        CHECK(tried(g.led(oid).db(oid), "insert into t values (1, 'x')") == "ok");
        g.same(oid);
        for (auto& x: g.servers) CHECK(x->sound(oid));
    }
    s.copies->halt();
    CHECK(says({.what = What::RENAME, .oid = A, .name = "w"}) == "57P01");
}

TEST_CASE("copies: statements on databases while others write", "[sql][copies]")
{
    // One that is asked for as somebody's transaction is confirmed goes into the log like any other.
    using What = DatabaseStatement::What;
    const size_t servers = GENERATE(size_t(1), size_t(3));
    INFO(servers << " servers");
    Group g(servers, {A, B}, "");
    REQUIRE(until([&] { return g.leader(A) && g.leader(B); }));
    bool ends = false;
    int next = 1, commits = 0;
    std::vector<fibers::fiber> writers;
    for (int w = 0; w < 4; w++) {
        writers.emplace_back([&] {
            while (!ends) {
                Server* const s = g.leader(A);
                if (!s) {
                    pass(1ms);
                    continue;
                }
                s->busy++;
                {
                    Database db = s->db(A).session();
                    commits += tried(db, std::format("insert into t values ({}, 'a')", next++)) == "ok";
                }
                s->busy--;
            }
        });
    }
    int done = 0;
    std::vector<std::string> bad;
    for (int i = 0; i < 40; i++) {
        Server* s = nullptr;
        REQUIRE(until([&] { return (s = g.leader(B)) != nullptr; }));
        const auto r = s->copies->confirm({.what = What::RENAME, .oid = B, .name = std::format("n{}", i)});
        if (r) done++;
        // On a machine that is full the lead may be lost.
        else if (const std::string why = to_string(r.error()); !why.contains("does not lead the group")) bad.push_back(why);
        pass(1ms);
    }
    ends = true;
    for (auto& w: writers) (void)w.join();
    CHECK(bad == std::vector<std::string>());
    CHECK(done > 20);
    CHECK(commits > 20);
}

TEST_CASE("copies: a server that has lost a database's file knows its name", "[sql][copies]")
{
    // Or it would do a statement that the others refuse.
    using What = DatabaseStatement::What;
    Group g(3, {A, B}, "", 5, [](Copies::Settings& s) { s.asks = false; });
    Server& bad = *g.servers[2];
    g.make_lead(A, *g.servers[0]);
    const auto name = [&](uint32_t oid) { return must(copies_impl::read_kept((bad.dir.path / "group.state").string()))->databases.at(oid).name; };
    must(g.led(A).copies->confirm({.what = What::RENAME, .oid = A, .name = "x"}));
    must(g.led(A).copies->confirm({.what = What::RENAME, .oid = B, .name = "y"}));
    REQUIRE(until([&] { return name(A) == "x" && name(B) == "y"; }));
    bad.stop();
    fs::remove(bad.dir.file(A));
    must(bad.open());
    REQUIRE(until([&] { return g.leader(A) && g.leader(A) != &bad; }));
    const auto r = g.led(A).copies->confirm({.what = What::RENAME, .oid = B, .name = "x"});
    REQUIRE_FALSE(r);
    CHECK(sqlstate(r.error()) == "42P04");
    must(g.led(A).copies->confirm({.what = What::RENAME, .oid = A, .name = "z"}));
    REQUIRE(until([&] { return name(A) == "z"; }));
    CHECK(name(B) == "y");
}

TEST_CASE("copies: files that came take their places, whatever cuts it short", "[sql][copies]")
{
    using namespace copies_impl;
    const auto put = [](const fs::path& p, const std::string& text) { must(write_text(p.string(), text)); };
    const auto text = [](const fs::path& p) {
        std::ifstream f(p);
        return f ? std::string(std::istreambuf_iterator<char>(f), {}) : std::string("none");
    };
    // Of 5: another name, to that of 6. 6: the name of 5. 7 goes. 8 is new. 9 gets a file and another name, that of 7. 10 as it was, 11 with a file.
    Kept had, now;
    had.server = now.server = 3;
    now.taken = true;
    now.state.index = 70;
    now.state.members.members.voters = had.state.members.members.voters = {1, 2, 3};
    for (const auto& [oid, name]: std::map<uint32_t, std::string>{{5, "five"}, {6, "a b%c\n"}, {7, "seven"}, {9, "nine"}, {10, "ten"}, {11, "eleven"}}) had.databases[oid].name = name;
    for (const auto& [oid, name]: std::map<uint32_t, std::string>{{5, "a b%c\n"}, {6, "five"}, {8, "eight"}, {9, "seven"}, {10, "ten"}, {11, "eleven"}}) now.databases[oid].name = name;
    for (const uint32_t oid: {8, 9, 11}) now.databases[oid].file = 5;
    now.databases[10].same = true;
    now.last_oid = 12;
    CHECK(to_text(must(kept_of(to_text(now)))) == to_text(now));
    int done = 0;
    for (int bad = 0; !done; bad++) {
        INFO("it is cut short at the path number " << bad);
        REQUIRE(bad < 100);
        const Dir d;
        const auto file = [&](const std::string& name) { return d.path / (name == "a b%c\n" ? "six" : name); };
        put(d.path / "group.state", to_text(had));
        for (const auto& [oid, x]: had.databases) put(file(x.name), std::format("old {}", oid));
        fs::create_directories(d.path / "incoming");
        put(d.path / "incoming" / "list", to_text(now));
        for (const uint32_t oid: {8, 9, 11}) put(d.path / "incoming" / std::format("{}.mdb", oid), std::format("new {}", oid));
        int n = 0;
        struct Crash {};
        try {
            must(Copies::put_incoming(d.path.string(), [&](uint32_t, const std::string& name) {
                if (n++ == bad) throw Crash{};
                return file(name).string();
            }));
            done = true;
        }
        catch (Crash) {}
        must(Copies::put_incoming(d.path.string(), [&](uint32_t, const std::string& name) { return file(name).string(); }));
        CHECK(text(file("five")) == "old 6");
        CHECK(text(file("a b%c\n")) == "old 5");
        CHECK(text(file("seven")) == "new 9");
        CHECK(text(file("eight")) == "new 8");
        CHECK(text(file("nine")) == "none");
        CHECK(text(file("ten")) == "old 10");
        CHECK(text(file("eleven")) == "new 11");
        CHECK_FALSE(fs::exists(d.path / "incoming"));
        const Kept k = must(kept_of(text(d.path / "group.state")));
        CHECK(k.state.index == 70);
        CHECK(k.taken);
        CHECK(k.databases.size() == 6);
        CHECK(std::ranges::none_of(k.databases, [](const auto& x) { return x.second.file || x.second.same; }));
        // Once more it does nothing.
        must(Copies::put_incoming(d.path.string(), [&](uint32_t, const std::string&) { return (d.path / "nowhere" / "x").string(); }));
    }
}

TEST_CASE("copies: roles are on every server", "[sql][copies]")
{
    Group g(3, {System, A, B}, "");
    Server& s = g.led(A);
    REQUIRE(until([&] { return s.leads(System) && s.leads(B); }));
    // Of the system database alone, of both, and of both with much of one's own.
    CHECK(tried(s.db(A), "create role r1 login") == "ok");
    CHECK(tried(s.db(A), "begin; create role r2; create table o (a int); grant select on o to r2; insert into o values (1); commit") == "ok");
    CHECK(tried(s.db(B), "begin; create role r3; insert into t select i, repeat('x', 300) from generate_series(1, 5000) i; commit") == "ok");
    CHECK(tried(s.db(A), "begin; create role r4; insert into t values (1, 'never'); rollback") == "ok");
    CHECK(tried(s.db(A), "begin; create role r5; insert into o values (2); create role r5; commit") == "42710");
    CHECK(tried(s.db(A), "rollback") == "ok");
    CHECK(tried(s.db(B), "begin; drop role r3; delete from t where id > 10; commit") == "ok");
    CHECK(tried(s.db(B), "alter role r1 password 'x'") == "ok");
    for (const uint32_t oid: {System, A, B}) g.same(oid);
    for (auto& x: g.servers) {
        CHECK(ask(x->db(A), "select string_agg(rolname, ' ' order by rolname) from pg_roles where rolname ~ '^r[0-9]'") == "r1 r2");
        CHECK(ask(x->db(A), "select has_table_privilege('r2', 'o', 'select'), (select count(*) from o)") == "t,1");
        CHECK(ask(x->db(B), "select count(*) from t") == "10");
        if (x.get() != &s) CHECK(tried(x->db(A), "create role no") == "25006");
    }
    // The next leader goes on with both.
    s.kill();
    Server& next = g.another(A, s);
    REQUIRE(until([&] { return next.leads(System) && next.leads(B); }));
    CHECK(tried(next.db(B), "begin; create role r6; insert into t values (20, ''); commit") == "ok");
    CHECK(tried(next.db(A), "drop role r2") == "2BP01");
    must(s.open());
    for (const uint32_t oid: {System, A, B}) g.same(oid);
    CHECK(ask(s.db(B), "select rolname, (select count(*) from t) from pg_roles where rolname = 'r6'") == "r6,11");
}

// The commit of the system database is waited for in the middle of the other one's, and somebody else shows that meanwhile.
TEST_CASE("copies: what a transaction with a role makes is seen by others at once", "[sql][copies]")
{
    Group g(3, {System, A}, "");
    Server& s = g.led(A);
    REQUIRE(until([&] { return s.leads(System); }));
    Database one(s.db(A).session()), two(s.db(A).session());
    CHECK(tried(two, "select 1") == "ok");
    struct Hook {
        // Between the two of them: that of the other database is agreed on, and not shown.
        explicit Hook(Storage& other)
        {
            sql::Storage::set_point_shown_hook([&other] { if (!other.all_shown()) fibers::this_fiber::sleep_for(5ms); });
        }
        ~Hook() { sql::Storage::set_point_shown_hook({}); }
    } hook(storage(s.db(A)));
    for (int i = 0; i < 20; i++) {
        INFO("round " << i);
        CHECK(tried(one, std::format("begin; create role r{}; create table x{} (a text); insert into x{} values ('a'); commit", i, i, i)) == "ok");
        CHECK(tried(two, std::format("insert into x{} values (repeat('b', 9000))", i)) == "ok");
        CHECK(ask(two, std::format("select sum(length(a)) from x{}", i)) == "9001");
        // The first large value makes a container.
        CHECK(tried(one, std::format("begin; create role q{}; create table y{} (a text); insert into y{} values (repeat('c', 9000)); commit", i, i, i)) == "ok");
        CHECK(tried(two, std::format("insert into y{} values (repeat('b', 9000))", i)) == "ok");
        CHECK(ask(two, std::format("select sum(length(a)) from y{}", i)) == "18000");
    }
    for (const uint32_t oid: {System, A}) g.same(oid);
}

// A check that fails among fibers that run: what the servers are at is said, and the fibers end before they are destroyed. Else all of it is an abort().
struct LetGo {
    Group& group;
    bool& ends;
    std::vector<std::vector<fibers::fiber>*> fibers;
    ~LetGo()
    {
        if (std::uncaught_exceptions()) std::cerr << "a check failed\n" << group.tell(A) << group.tell(B) << std::flush;
        ends = true;
        for (auto* some: fibers) for (auto& f: *some) if (f.joinable()) (void)f.join();
    }
};

TEST_CASE("copies: a transaction of two databases is there as a whole, or not at all", "[sql][copies]")
{
    const char* const other = std::getenv("MEMORIA_COPIES_SEED");
    const char* const longer = std::getenv("MEMORIA_COPIES_SECONDS");
    const uint64_t seed = other ? GENERATE_COPY(values({std::strtoull(other, nullptr, 10)})) : GENERATE(1ull, 2ull);
    INFO("seed " << seed);
    std::mt19937_64 dice(seed);
    const auto pick = [&](uint64_t n) { return dice() % n; };
    Group g(3, {System, A, B}, "", seed, [&](Copies::Settings& s) {
        s.piece_bytes = 400;
        s.queue_bytes = 4000;
        s.entry_bytes = 1500;
        s.state_every = 20ms;
    });
    g.net.bad = unsigned(pick(6));
    struct Told {
        uint32_t oid;
        int id;
        std::string what;
    };
    std::vector<Told> told;
    std::vector<fibers::fiber> writers;
    bool ends = false;
    int next = 1, commits = 0;
    for (int w = 0; w < 4; w++) {
        writers.emplace_back([&, oid = w % 2 ? A : B, w] {
            while (!ends) {
                Server* s = g.leader(oid);
                if (!s) {
                    pass(2ms);
                    continue;
                }
                s->busy++;
                std::optional<Database> own(s->db(oid).session());
                const int id = next++;
                const std::string row = std::format("insert into t values ({}, '')", id);
                std::string text;
                bool role = true;
                switch (id % 7) {
                    case 0: text = std::format("begin; {}; create role r{}; create table x{} (a int); commit", row, id, id); break;
                    case 1: text = std::format("begin; insert into t select 1000000 + i, repeat('y', 50) from generate_series(1, 60) i; "
                                               "delete from t where id > 1000000; {}; create role r{}; commit", row, id); break;
                    case 2: case 3: text = row; role = false; break;
                    default: text = std::format("begin; create role r{}; {}; commit", id, row);
                }
                const std::string r = tried(*own, text);
                if (r != "ok") (void)own->exec("rollback");
                if (role) {
                    told.push_back({oid, id, r});
                    commits += r == "ok";
                }
                own.reset();
                s->busy--;
                if (w > 1) pass(1ms);
            }
        });
    }
    const LetGo let_go{g, ends, {&writers}};
    const auto end = Clock::now() + std::chrono::seconds(longer ? std::atoi(longer) : 3);
    while (Clock::now() < end) {
        pass(std::chrono::milliseconds(20 + pick(150)));
        Server& s = *g.servers[pick(3)];
        switch (pick(4)) {
            case 0: s.kill(); pass(std::chrono::milliseconds(pick(200))); must(s.open()); break;
            case 1: g.net.cut(s.id); pass(std::chrono::milliseconds(pick(400))); g.net.heal(); break;
            case 2:
                s.closing = true;
                REQUIRE(until([&] { return !s.busy; }));
                s.closing = false;
                s.stop();
                must(s.open());
                break;
            default: break;
        }
    }
    g.net.bad = 0;
    REQUIRE(until([&] { return g.leader(A) && g.leader(B) && g.leader(System); }));
    ends = true;
    for (auto& w: writers) (void)w.join();
    INFO(told.size() << " transactions, " << commits << " told that they are there");
    CHECK(commits > 10);
    for (const uint32_t oid: {System, A, B}) g.same(oid);
    const auto ids = [&](uint32_t oid, const std::string& q) {
        std::set<int> r;
        auto s = must(g.servers[0]->db(oid).prepare(q));
        while (must(s.step())) r.insert(std::stoi(*format(s.column(0))));
        return r;
    };
    const auto roles = ids(A, "select substr(rolname, 2)::int from pg_roles where rolname ~ '^r[0-9]+$'");
    const std::map<uint32_t, std::set<int>> rows{{A, ids(A, "select id from t")}, {B, ids(B, "select id from t")}};
    for (const Told& t: told) {
        INFO("transaction " << t.id << " was told " << t.what);
        CHECK(roles.contains(t.id) == rows.at(t.oid).contains(t.id));
        if (t.what == "ok") CHECK(roles.contains(t.id));
        else if (t.what != "40003") CHECK_FALSE(roles.contains(t.id));
    }
}

// ---- The list of servers (docs/group-servers-design.md)

namespace {
// The number of the one that comes, or the error's state.
std::string changed(Server& s, const ServersChange& c)
{
    const auto r = s.copies->change_servers(c);
    return r ? std::to_string(*r) : state(r.error());
}
std::set<uint64_t> votes(const Server& s)
{
    const auto v = s.copies->status().votes;
    return {v.begin(), v.end()};
}
using Ids = std::set<uint64_t>;
// Who votes is who the list has, and nobody comes or goes any more. Whoever leads may change meanwhile.
bool carried_out(Group& g, const Ids& ids, std::chrono::seconds most = 30s)
{
    const bool r = until([&] {
        Server* const l = g.leader(A);
        if (!l || votes(*l) != ids) return false;
        const auto st = l->copies->status();
        const auto list = l->copies->servers();
        Ids there;
        for (const auto& [id, at]: list.all) if (!at.goes) there.insert(id);
        return st.leader == l->id && st.waits_for.empty() && there == ids && list.all.size() == ids.size();
    }, most);
    if (!r) {
        if (Server* const l = g.leader(A)) UNSCOPED_INFO("waits for: " << l->copies->status().waits_for);
        UNSCOPED_INFO(g.tell(A));
    }
    return r;
}
// All that run have the list of this one, and talk with nobody else.
void one_list(Group& g, Server& of)
{
    const GroupServers list = of.copies->servers();
    std::set<uint64_t> ids;
    for (const auto& [id, at]: list.connected().all) ids.insert(id);
    for (auto& s: g.servers) {
        if (!s->up()) continue;
        INFO("server " << s->id);
        CHECK(until([&] { return s->copies->servers() == list && g.net.list(s->id) == ids; }));
    }
}
}

TEST_CASE("copies: who of a list is to be connected, and who was removed", "[sql][copies]")
{
    GroupServers s{{{1, {"a", 1}}, {2, {"b", 1, "", true}}, {4, {"c", 1, "four"}}}, 5};
    CHECK(s.connected() == s);
    CHECK_FALSE(s.removed(0));
    CHECK_FALSE(s.removed(2));
    CHECK(s.removed(3));
    CHECK(s.removed(5));
    CHECK_FALSE(s.removed(6));
    const auto without = [&](GroupServers::One one) {
        GroupServers next = s;
        next.all[6] = std::move(one);
        next.highest = 6;
        return !next.connected().all.contains(2);
    };
    CHECK(without({"B", 1}));                   // where it was
    CHECK(without({"d", 7, "B"}));              // with its certificate
    CHECK_FALSE(without({"b", 2}));             // on its machine, and nobody has named a certificate
    CHECK_FALSE(without({"b", 1, "", true}));   // both go
    CHECK_FALSE(without({"a", 1}));             // one that stays is in nobody's way
}

TEST_CASE("copies: the group has one list of its servers", "[sql][copies]")
{
    Group g(3, {A}, "", 11);
    Server& lead = *g.servers[0];
    Server& other = *g.servers[1];
    g.make_lead(A, lead);
    REQUIRE(until([&] { return lead.copies->status().leader == lead.id && lead.leads(A); }));
    one_list(g, lead);
    CHECK(lead.copies->servers().highest == 3);

    // What can't be.
    CHECK(changed(other, {.comes = {{"host4", 1}}}) == "25006");
    CHECK(changed(lead, {}) == "22023");
    CHECK(changed(lead, {.comes = {{"", 1}}}) == "22023");
    CHECK(changed(lead, {.comes = {{"host4", 0}}}) == "22023");
    CHECK(changed(lead, {.comes = {{"HOST2", 7000}}}) == "42710");
    CHECK(changed(lead, {.comes = {{"host4", 1, "host2"}}}) == "42710");
    CHECK(changed(lead, {.goes = 4}) == "42704");
    CHECK(lead.copies->servers().highest == 3);

    // One comes. It is in the list, also of a server that is opened again with what its command line says, or without one.
    CHECK(changed(lead, {.comes = {{"host4", 7000, "db4.lab"}}}) == "4");
    CHECK(lead.copies->servers().all.at(4) == GroupServers::One{"host4", 7000, "db4.lab"});
    one_list(g, lead);
    CHECK(tried(lead.db(A), "insert into t values (1, 'x')") == "ok");
    other.kill();
    must(other.open());
    CHECK(until([&] { return other.copies->servers() == lead.copies->servers(); }));      // the last entries may come from the log
    other.stop();
    other.with = [](Copies::Settings& s) { s.servers.clear(); };
    must(other.open());
    CHECK(other.copies->servers() == lead.copies->servers());                             // and a server that was stopped has it in its state
    one_list(g, lead);

    // One at a time, but this one may be taken back. Its number is no other's after that.
    CHECK(changed(lead, {.comes = {{"host5", 7000}}}) == "55000");
    CHECK(changed(lead, {.goes = 2}) == "55000");
    CHECK(changed(lead, {.comes = {{"host5", 7000}}, .goes = 4}) == "55000");
    CHECK(changed(lead, {.goes = 4}) == "0");
    CHECK(until([&] { return !lead.copies->servers().all.contains(4); }));      // it was a learner already
    CHECK(lead.copies->servers().removed(4));
    one_list(g, lead);
    CHECK(changed(lead, {.goes = 4}) == "42704");
    CHECK(changed(lead, {.comes = {{"host4", 7000, "db4.lab"}}}) == "5");
    one_list(g, lead);

    // All of them know it from their directories.
    const GroupServers last = lead.copies->servers();
    for (auto& s: g.servers) s->kill();
    for (auto& s: g.servers) must(s->open());
    for (auto& s: g.servers) CHECK(until([&] { return s->copies->servers() == last; }));
    CHECK(tried(g.led(A).db(A), "insert into t values (2, 'x')") == "ok");
    g.same(A);
}

TEST_CASE("copies: two lists that are asked for at once", "[sql][copies]")
{
    Group g(3, {A}, "");
    Server& lead = g.led(A);
    std::vector<std::string> got(4);
    std::vector<fibers::fiber> all;
    for (size_t i = 0; i < got.size(); i++) {
        all.emplace_back([&, i] { got[i] = changed(lead, {.comes = {{std::format("new{}", i), 1}}}); });
    }
    for (auto& f: all) (void)f.join();
    std::ranges::sort(got);
    CHECK(got == std::vector<std::string>{"4", "55000", "55000", "55000"});
    one_list(g, lead);
}

TEST_CASE("copies: a list whose leader is lost is there or not, and its number is no other's", "[sql][copies]")
{
    Group g(3, {A}, "", 5);
    uint64_t highest = 3;
    int lost = 0, there = 0;
    for (int i = 0; i < 12; i++) {
        g.net.bad = i % 3 ? 10 : 0;
        Server& s = g.led(A);
        const bool cut = i % 2;
        std::string got;
        fibers::fiber asks([&] { got = changed(s, {.comes = {{std::format("new{}", i), 1}}}); });
        if (cut) {
            for (int n = i / 2; n; n--) fibers::this_fiber::yield();
            g.net.cut(s.id);
            (void)until([&] { return !s.leads(A); });
            g.net.heal();
        }
        (void)asks.join();
        g.net.bad = 0;
        Server* now = nullptr;
        REQUIRE(until([&] { return (now = g.leader(A)) && now->copies->status().settled; }));
        one_list(g, *now);
        const GroupServers list = now->copies->servers();
        INFO(i << ": " << got);
        if (got.size() < 5) {
            CHECK(std::stoull(got) == highest + 1);
            CHECK(list.all.contains(highest + 1));
            there++;
        }
        else {
            CHECK((got == "40003" || got == "25006"));
            lost++;
        }
        CHECK(list.highest <= highest + 1);
        highest = list.highest;
        if (list.all.contains(highest) && highest > 3) {
            // The lead may be lost by chance.
            REQUIRE(until([&] {
                Server* l = g.leader(A);
                if (l && l->copies->servers().all.contains(highest)) (void)changed(*l, {.goes = highest});
                return l && !l->copies->servers().all.contains(highest);
            }));
        }
    }
    INFO(there << " there, " << lost << " lost");
    CHECK(there > 3);
}

TEST_CASE("copies: a state from another server has the list", "[sql][copies]")
{
    Group g(3, {A}, "", 1, [](Copies::Settings& s) { s.keep = 5; });
    Server& away = *g.servers[2];
    g.make_lead(A, *g.servers[0]);
    g.same(A);
    away.kill();
    REQUIRE(until([&] { return changed(g.led(A), {.comes = {{"host4", 7000}}}) == "4"; }));
    int next = 1;
    REQUIRE(until([&] {
        CHECK(tried(g.led(A).db(A), std::format("insert into t values ({}, repeat('r', 1000))", next++)) == "ok");
        return g.servers[0]->copies->status().kept > 20 && g.servers[1]->copies->status().kept > 20;
    }));
    must(away.open());
    CHECK_FALSE(away.copies->servers().all.contains(4));
    took(g, away, 0);
    CHECK(away.copies->servers() == g.led(A).copies->servers());
    CHECK(away.copies->servers().all.contains(4));
    one_list(g, g.led(A));
    away.kill();
    must(away.open());
    CHECK(away.copies->servers().all.contains(4));
    g.same(A);
}

TEST_CASE("copies: a server that was removed serves nobody, and does not start again", "[sql][copies]")
{
    Group g(3, {A, B}, "", 3);
    const bool leads = GENERATE(false, true);
    INFO((leads ? "the leader" : "a follower"));
    Server& gone = *g.servers[2];
    Server& first = *g.servers[0];
    g.make_lead(A, leads ? gone : first);
    REQUIRE(until([&] { return g.leader(B); }));
    CHECK(tried(g.led(A).db(A), "insert into t values (1, 'x')") == "ok");
    g.same(A);
    // As if the others had such a list, and it can't know.
    GroupServers without = first.copies->servers();
    without.all.erase(3);
    g.net.listed(1, without);
    g.net.listed(2, without);
    CHECK(until([&] { return gone.copies->status().removed; }));
    for (const uint32_t oid: {A, B}) {
        CHECK(until([&] { return gone.dbs.at(oid).stopped.starts_with("server 3 was removed from its group, as server "); }));
        CHECK_FALSE(gone.usable(oid));
        CHECK(tried(gone.db(oid), "insert into t values (9, 'x')") != "ok");
    }
    CHECK_THAT(gone.copies->status().trouble, Catch::Matchers::ContainsSubstring("was removed from its group"));
    CHECK(gone.copies->status().leader == 0);
    CHECK(changed(gone, {.goes = 1}) == "57P01");
    CHECK(state(gone.copies->confirm({.what = DatabaseStatement::What::RENAME, .oid = A, .name = "x"}).error()) == "57P01");
    // The others go on.
    REQUIRE(until([&] { const Server* l = g.leader(A); return l && l != &gone; }));
    CHECK(tried(g.led(A).db(A), "insert into t values (2, 'y')") == "ok");
    if (leads) gone.stop();
    else gone.kill();
    const auto r = gone.open();
    REQUIRE_FALSE(r);
    CHECK_THAT(to_string(r.error()), Catch::Matchers::ContainsSubstring("server 3 was removed from its group"));
    g.same(A);
}

TEST_CASE("copies: who can't follow a list has that of its command line", "[sql][copies]")
{
    Group g(3, {A}, "", 1, [](Copies::Settings& s) { s.follows = {}; });
    Server& lead = g.led(A);
    CHECK(changed(lead, {.comes = {{"host4", 7000}}}) == "55000");
    CHECK(tried(lead.db(A), "insert into t values (1, 'x')") == "ok");
    Server& s = *g.servers[lead.id == 1 ? 1 : 0];
    s.stop();
    s.with = [](Copies::Settings& x) { x.follows = {}; x.servers.at(3).host = "elsewhere"; };
    must(s.open());
    CHECK(s.copies->servers().all.at(3).host == "elsewhere");
    s.stop();
    s.with = [](Copies::Settings& x) { x.servers.clear(); };
    must(s.open());                             // it has one of its own, which was the last one
    CHECK(s.copies->servers().all.at(3).host == "elsewhere");
    s.stop();
    // That is this server's own word. Before the group has confirmed a list its command line counts, and after that it does not.
    const std::string directory = s.dir.path.string();
    const auto said = [&](const char* host) {
        std::map<uint64_t, GroupServers::One> all = lead.copies->servers().all;
        all.at(3).host = host;
        return must(Copies::at(directory, all));
    };
    CHECK(said("there").servers.all.at(3).host == "there");
    CHECK(said("there").there);
    CHECK(said("there").server == s.id);
    s.with = {};
    must(s.open());
    CHECK(s.copies->servers().all.at(3).host == lead.copies->servers().all.at(3).host);
    g.same(A);
}

namespace {
// Writes all the time where A is led. Whoever loses the lead meanwhile says so, and nothing that was told to be there is gone.
struct Writes {
    Group& g;
    bool ends{};
    int next{1};
    std::set<int> there;
    std::vector<std::string> odd;
    std::vector<fibers::fiber> f;
    explicit Writes(Group& g): g(g)
    {
        f.emplace_back([this] {
            while (!ends) {
                Server* const s = this->g.leader(A);
                if (s) {
                    s->busy++;
                    const int id = next++;
                    const std::string r = tried(s->db(A), std::format("insert into t values ({}, 'w')", id));
                    if (r == "ok") there.insert(id);
                    else {
                        (void)s->db(A).exec("rollback");
                        if (r != "40003" && r != "25006" && r != "57P01" && r != "40001") odd.push_back(r);
                    }
                    s->busy--;
                }
                pass(1ms);
            }
        });
    }
    void end()
    {
        ends = true;
        for (auto& x: f) if (x.joinable()) (void)x.join();
    }
    ~Writes() { end(); }
    void all_there()
    {
        end();
        CHECK(odd == std::vector<std::string>());
        g.same(A);
        std::set<int> ids;
        REQUIRE(until([&] {
            ids.clear();
            auto q = g.led(A).db(A).prepare("select id from t");
            Expected<bool> r = q ? q->step() : std::unexpected(std::move(q.error()));
            for (; r && *r; r = q->step()) ids.insert(std::stoi(*format(q->column(0))));
            return bool(r);
        }));
        CHECK(std::ranges::includes(ids, there));
        CHECK(there.size() > 5);
    }
};
// What the members were, one after another, as the servers that led knew them.
struct Steps {
    Group& g;
    bool ends{};
    std::vector<Ids> all;
    fibers::fiber f;
    explicit Steps(Group& g): g(g), f([this] {
        while (!ends) {
            if (const Server* const l = this->g.leader(A)) if (const Ids now = votes(*l); all.empty() || all.back() != now) all.push_back(now);
            fibers::this_fiber::yield();
        }
    }) {}
    ~Steps() { ends = true; (void)f.join(); }
};
GroupServers::One host(uint64_t n) { return {std::format("host{}", n), 7000}; }
}

TEST_CASE("copies: a server comes to a group, and gets all from it", "[sql][copies]")
{
    Group g(3, {A, B}, "insert into t values (1000000, 'before the group')", 1);
    Server& lead = *g.servers[0];
    g.make_lead(A, lead);
    Writes writes(g);
    REQUIRE(changed(lead, {.comes = host(4)}) == "4");
    CHECK(until([&] { return lead.copies->status().waits_for.contains("does not answer: it may not have been started yet") && lead.copies->status().waits_at == 4; }));
    CHECK(votes(lead) == Ids{1, 2, 3});
    Server& n = g.comes(4, lead.copies->servers());
    {
        const bool usable = n.usable(A);
        const auto has = n.copies->databases();
        if (n.copies->status().begins) {
            CHECK(has == std::map<uint32_t, std::string>());
            CHECK_FALSE(usable);
        }
        else CHECK(until([&] { return n.states == 1; }));       // it has got all by now
    }
    REQUIRE(carried_out(g, {1, 2, 3, 4}));
    CHECK_FALSE(n.copies->status().begins);
    CHECK(n.states == 1);
    one_list(g, g.led(A));
    pass(50ms);
    writes.all_there();
    g.same(B);
    CHECK(ask(n.db(B), "select s from t where id = 1000000") == "before the group");
    // It is a server like the others: with the same command, and without what it was told.
    n.kill();
    must(n.open());
    n.stop();
    n.with = [](Copies::Settings& s) { s.joins = false; s.servers.clear(); };
    must(n.open());
    g.make_lead(A, n);
    CHECK(tried(n.db(A), "insert into t values (1000001, 'led by 4')") == "ok");
    CHECK(until([&] { return n.leads(B) && tried(n.db(B), "insert into t values (1000001, 'led by 4')") == "ok"; }));
    g.same(A);
    g.same(B);
    CHECK(n.states == 1);
}

// What it is told is for its first questions only.
TEST_CASE("copies: a new server that is told of one other tells nobody that he was removed", "[sql][copies]")
{
    Group g(3, {A}, "insert into t values (1000000, 'x')", 10);
    Server& lead = *g.servers[1];
    g.make_lead(A, lead);
    REQUIRE(changed(lead, {.comes = host(4)}) == "4");
    Server& n = g.comes(4, {{{2, host(2)}, {4, host(4)}}, 4});
    // The others talk to it as soon as they have the list.
    CHECK(until([&] { return n.copies->status().leader == 2; }));
    g.make_lead(A, *g.servers[2]);
    g.make_lead(A, lead);
    REQUIRE(carried_out(g, {1, 2, 3, 4}));
    for (auto& s: g.servers) CHECK_FALSE(s->copies->status().removed);
    one_list(g, lead);
    g.same(A);
}

TEST_CASE("copies: a server that is lost is replaced, at its own address", "[sql][copies]")
{
    Group g(3, {A, B}, "", 2);
    Server& lead = *g.servers[1];
    g.make_lead(A, lead);
    Writes writes(g);
    // As long as it answers it has its address.
    CHECK(until([&] { return changed(lead, {.comes = host(3), .goes = 3}) == "42710"; }));
    g.servers[2]->kill(false);
    Steps steps(g);
    REQUIRE(until([&] { return changed(g.led(A), {.comes = host(3), .goes = 3}) == "4"; }));
    Server& n = g.comes(4, g.led(A).copies->servers());
    REQUIRE(carried_out(g, {1, 2, 4}));
    CHECK(steps.all == std::vector<Ids>{{1, 2, 3}, {1, 2}, {1, 2, 4}});     // first it goes, so a majority is never larger than it was
    CHECK(g.led(A).copies->servers().removed(3));
    one_list(g, g.led(A));
    pass(50ms);
    writes.all_there();
    g.same(B);
    CHECK(n.sound(A));
    // The old directory, should it be found once more: nobody wants it.
    Server& old = *g.servers[2];
    must(old.open());
    CHECK(until([&] { return old.copies->status().removed; }));
    old.stop();
    g.same(A);
}

TEST_CASE("copies: a server that answers stays till the new one has its vote", "[sql][copies]")
{
    Group g(3, {A}, "", 3);
    const bool leads = GENERATE(false, true);
    INFO((leads ? "the leader" : "a follower") << " is replaced");
    Server& gone = *g.servers[2];
    g.make_lead(A, leads ? gone : *g.servers[0]);
    Writes writes(g);
    Steps steps(g);
    REQUIRE(until([&] { return changed(g.led(A), {.comes = host(4), .goes = 3}) == "4"; }));
    pass(400ms);
    CHECK(votes(g.led(A)) == Ids{1, 2, 3});
    CHECK(gone.sound(A));
    g.comes(4, g.led(A).copies->servers());
    REQUIRE(carried_out(g, {1, 2, 4}));
    // A short step may be missed here when the machine is busy.
    CHECK(steps.all.front() == Ids{1, 2, 3});
    CHECK(steps.all.back() == Ids{1, 2, 4});
    CHECK(std::ranges::all_of(steps.all, [](const Ids& s) { return s.size() >= 3; }));
    CHECK(until([&] { return gone.copies->status().removed; }));
    CHECK(until([&] { return !gone.busy; }));
    gone.stop();
    pass(50ms);
    writes.all_there();
}

TEST_CASE("copies: a server that comes is taken back, and who was to go for it stays", "[sql][copies]")
{
    Group g(3, {A}, "", 4);
    Server& lead = *g.servers[0];
    g.make_lead(A, lead);
    SECTION("one that was never started") {
        REQUIRE(until([&] { return changed(lead, {.comes = host(4), .goes = 3}) == "4"; }));
        CHECK(until([&] { return lead.copies->status().waits_for.contains("does not answer: it may not have been started yet") && lead.copies->status().waits_at == 4; }));
        CHECK(changed(lead, {.goes = 3}) == "55000");
        CHECK(changed(lead, {.comes = host(5), .goes = 4}) == "55000");
        CHECK(changed(lead, {.goes = 4}) == "0");
    }
    SECTION("the leader was to go") {
        REQUIRE(until([&] { return changed(lead, {.comes = host(4), .goes = 1}) == "4"; }));
        CHECK(until([&] { return lead.copies->status().waits_for.contains("does not answer: it may not have been started yet") && lead.copies->status().waits_at == 4; }));
        CHECK(changed(lead, {.goes = 4}) == "0");
    }
    SECTION("one that gets its files") {
        REQUIRE(until([&] { return changed(lead, {.comes = host(4), .goes = 3}) == "4"; }));
        Server& n = g.comes(4, lead.copies->servers());
        n.holds = true;
        REQUIRE(until([&] { return n.states == 1; }));
        CHECK(changed(lead, {.goes = 4}) == "0");
        CHECK(until([&] { return n.copies->status().removed; }));
        n.holds = false;
        n.kill();
        CHECK_FALSE(n.open());
        n.copies.reset();
    }
    REQUIRE(carried_out(g, {1, 2, 3}));
    one_list(g, g.led(A));
    CHECK(lead.copies->servers().highest == 4);
    REQUIRE(until([&] { return changed(g.led(A), {.comes = host(4)}) == "5"; }));
    g.comes(5, g.led(A).copies->servers());
    REQUIRE(carried_out(g, {1, 2, 3, 5}));
    g.same(A);
}

TEST_CASE("copies: a new server that is killed on its way", "[sql][copies]")
{
    Group g(3, {A, B}, "", 5);
    Writes writes(g);
    REQUIRE(until([&] { return changed(g.led(A), {.comes = host(4)}) == "4"; }));
    Server& n = g.comes(4, g.led(A).copies->servers());
    const bool all = GENERATE(false, true);
    INFO((all ? "its directory is lost too" : "its directory stays"));
    const auto dies = [&] {
        n.kill(!all);
        if (all) n.dir = Dir();
        n.holds = false;
        must(n.open());
    };
    dies();
    SECTION("before it has anything") {}
    SECTION("when its files are there, and not in their places") {
        n.holds = true;
        REQUIRE(until([&] { return n.states == 1; }));
        REQUIRE(fs::exists(n.dir.path / "incoming" / "list"));
        dies();
        // With nothing it asks once more, and may have got it by now.
        if (all) CHECK(until([&] { return n.states == 2; }));
        else CHECK_FALSE(n.copies->status().begins);
    }
    SECTION("who leads is lost, and who gives the files") {
        n.holds = true;
        REQUIRE(until([&] { return n.states == 1; }));
        Server& l = g.led(A);
        REQUIRE(until([&] { return !l.busy; }));
        l.kill();
        g.another(A, l);
        must(l.open());
        dies();
    }
    REQUIRE(carried_out(g, {1, 2, 3, 4}));
    CHECK(until([&] { return n.sound(A) && n.sound(B); }));
    pass(50ms);
    writes.all_there();
    g.same(B);
}

TEST_CASE("copies: a server that had a vote does not begin with an empty directory", "[sql][copies]")
{
    Group g(3, {A}, "", 6);
    Writes writes(g);
    REQUIRE(until([&] { return changed(g.led(A), {.comes = host(4)}) == "4"; }));
    const GroupServers told = g.led(A).copies->servers();
    Server& n = g.comes(4, told);
    REQUIRE(carried_out(g, {1, 2, 3, 4}));
    REQUIRE(until([&] { return !n.busy; }));
    n.kill(false);
    n.dir = Dir();
    const int had = n.states;
    must(n.open());
    CHECK(until([&] { return n.copies->status().trouble.contains("server 4 has had a vote in the group"); }));
    CHECK(n.copies->status().trouble.contains("msql_group_replace(4, ..)"));
    pass(300ms);
    CHECK(n.states == had);
    CHECK(n.copies->status().begins);
    CHECK_FALSE(n.copies->servers().removed(4));
    // It is as one that is not there: another number takes its place, at its address.
    REQUIRE(until([&] { return changed(g.led(A), {.comes = host(4), .goes = 4}) == "5"; }));
    n.kill(false);
    g.comes(5, g.led(A).copies->servers());
    REQUIRE(carried_out(g, {1, 2, 3, 5}));
    pass(50ms);
    writes.all_there();
}

TEST_CASE("copies: one server becomes five, and one again", "[sql][copies]")
{
    Group g(1, {A, B}, "insert into t values (1000000, 'x')", 7);
    Writes writes(g);
    Ids ids{1};
    for (uint64_t n = 2; n <= 5; n++) {
        REQUIRE(until([&] { return changed(g.led(A), {.comes = host(n)}) == std::to_string(n); }));
        g.comes(n, g.led(A).copies->servers());
        ids.insert(n);
        REQUIRE(carried_out(g, ids));
    }
    for (const uint64_t n: {3, 1, 5, 2}) {
        REQUIRE(until([&] { return changed(g.led(A), {.goes = n}) == "0"; }));
        ids.erase(n);
        REQUIRE(carried_out(g, ids));
        Server& s = *g.servers[n - 1];
        CHECK(until([&] { return s.copies->status().removed && !s.busy; }));
        s.stop();
    }
    CHECK(changed(g.led(A), {.goes = 4}) == "55000");       // the last one
    pass(50ms);
    writes.all_there();
    CHECK(g.led(A).id == 4);
    CHECK(ask(g.led(B).db(B), "select id from t") == "1000000");
}

// Who is elected needs it to confirm anything, and it needs a state for that.
TEST_CASE("copies: a server that was away for too long is the only other one that is left", "[sql][copies]")
{
    Group g(3, {A, B}, "", 9, [](Copies::Settings& s) { s.keep = 5; });
    Server& away = *g.servers[2];
    Server& stays = *g.servers[0];
    g.make_lead(A, *g.servers[1]);
    g.same(A);
    away.kill();
    int next = 1;
    REQUIRE(until([&] {
        CHECK(tried(g.led(A).db(A), std::format("insert into t values ({}, repeat('r', 1000))", next++)) == "ok");
        return stays.copies->status().kept > 30 && g.servers[1]->copies->status().kept > 30;
    }));
    g.same(A);
    g.servers[1]->kill();
    must(away.open());
    took(g, away, 0);
    Server& lead = g.led(A);
    CHECK(tried(lead.db(A), std::format("insert into t values ({}, 'r')", next++)) == "ok");
    g.same(A);
    g.same(B);
    CHECK(ask(away.db(A), "select count(*) from t") == std::to_string(next - 1));
    // And the one that is lost is replaced.
    REQUIRE(until([&] { return changed(g.led(A), {.comes = host(2), .goes = 2}) == "4"; }));
    g.comes(4, g.led(A).copies->servers());
    CHECK(carried_out(g, {1, 3, 4}));
    g.same(A);
}

TEST_CASE("copies: what a server that comes or goes is refused", "[sql][copies]")
{
    Group g(3, {A}, "", 8);
    Server& lead = *g.servers[0];
    g.make_lead(A, lead);
    SECTION("too few would be left") {
        g.servers[1]->kill();
        pass(200ms);                                        // it is known to be gone
        CHECK(changed(lead, {.goes = 3}) == "55000");
        CHECK(lead.copies->servers().all.size() == 3);
        must(g.servers[1]->open());
        CHECK(until([&] { return changed(lead, {.goes = 3}) == "0"; }));
        CHECK(carried_out(g, {1, 2}));
    }
    SECTION("this server has no address of another one") {
        lead.stop();
        // As a directory of a server that did not know of lists yet: nothing but the command line says who is there.
        lead.with = [](Copies::Settings& s) { s.servers.erase(3); };
        const std::string path = (lead.dir.path / "group.state").string();
        auto kept = must(copies_impl::read_kept(path));
        kept->servers = {};
        must(copies_impl::write_kept(path, *kept));
        must(lead.open());
        g.make_lead(A, lead);
        pass(500ms);
        CHECK(votes(g.led(A)) == Ids{1, 2, 3});             // nothing is done by a list that the group did not confirm
        g.make_lead(A, lead);
        CHECK(changed(lead, {.comes = host(4)}) == "55000");
    }
    SECTION("one that joins") {
        Server n(g.net, 4, 0, made({A}, ""), {A});
        n.told = {{4, host(4)}, {1, host(1)}};
        auto r = n.open();
        REQUIRE_FALSE(r);
        CHECK_THAT(to_string(r.error()), Catch::Matchers::ContainsSubstring("can't bring database 5"));
        n.dbs.clear();
        g.net.removed(4, {});
        n.copies.reset();
        n.dir = Dir();
        n.with = [](Copies::Settings& s) { s.follows = {}; };
        r = n.open();
        REQUIRE_FALSE(r);
        CHECK_THAT(to_string(r.error()), Catch::Matchers::ContainsSubstring("has to follow its list"));
    }
}

TEST_CASE("copies: whatever happens to servers and messages", "[sql][copies]")
{
    // MEMORIA_COPIES_SEED and MEMORIA_COPIES_SECONDS: another run, or a longer one.
    const char* const other = std::getenv("MEMORIA_COPIES_SEED");
    const char* const longer = std::getenv("MEMORIA_COPIES_SECONDS");
    const uint64_t seed = other ? GENERATE_COPY(values({std::strtoull(other, nullptr, 10)})) : GENERATE(1ull, 2ull, 3ull, 4ull, 5ull, 6ull);
    INFO("seed " << seed);
    const bool moves = (seed - 1) % 6 >= 3;         // servers come and go too
    std::mt19937_64 dice(seed);
    const auto pick = [&](uint64_t n) { return dice() % n; };
    Group g(3, {A, B}, "", seed, [&](Copies::Settings& s) {
        s.piece_bytes = 500;
        s.queue_bytes = 4000;
        s.entry_bytes = 2000;
        s.state_every = 20ms;
        // Else no server lacks what the others have no more. A database in messages of 2000 bytes takes longer than anybody leads here.
        if (seed % 2) s.keep = 30, s.entry_bytes = 200000;
    });
    g.net.bad = unsigned(pick(8));
    // Two rows of one transaction, and what its writer was told.
    struct Told {
        uint32_t oid;
        int id;
        std::string what;
    };
    std::vector<Told> told;
    std::vector<fibers::fiber> writers;
    bool ends = false;
    int next = 1, commits = 0;
    for (int w = 0; w < 4; w++) {
        writers.emplace_back([&, oid = w % 2 ? A : B, w] {
            while (!ends) {
                Server* s = g.leader(oid);
                if (!s) {
                    pass(2ms);
                    continue;
                }
                s->busy++;
                std::optional<Database> own(s->db(oid).session());
                Database& db = *own;
                const int id = next;
                next += 2;
                std::string text;
                switch (w == 0 ? id % 23 : 1) {
                    case 0: text = std::format("begin; create table x{} (a int); insert into t values ({}, 'a'), ({}, 'b'); commit", id, id, id + 1); break;
                    case 3: text = std::format("begin; insert into t select 1000000 + i, repeat('y', 50) from generate_series(1, 200) i; "
                                               "delete from t where id > 1000000; insert into t values ({}, 'a'), ({}, 'b'); commit", id, id + 1); break;
                    default: text = std::format("insert into t values ({}, 'a'), ({}, 'b')", id, id + 1);
                }
                const std::string r = tried(db, text);
                if (r != "ok") (void)db.exec("rollback");
                told.push_back({oid, id, r});
                commits += r == "ok";
                own.reset();
                s->busy--;
            }
        });
    }
    // What is odd, unless the server was removed meanwhile: then its databases stop under whoever reads.
    const auto fails = [&](const Server& s, const Error& e, std::vector<std::string>& odd) {
        if (!s.up() || !s.copies->status().removed) odd.push_back(to_string(e));
    };
    // Who reads where it is led sees all that anybody was told of before (RL14), and nobody goes back on one server (RL16).
    // And all that anybody has seen, on any server (RL17).
    std::map<uint32_t, std::set<int>> seen_by_all;
    const auto lacks = [](const std::set<int>& before, const std::set<int>& ids) {
        std::vector<int> r;
        std::ranges::set_difference(before, ids, std::back_inserter(r));
        return r;
    };
    std::vector<std::string> old;
    size_t led_reads = 0, reads = 0, lost_leads = 0, overlaps = 0;
    std::vector<fibers::fiber> readers;
    for (int n = 0; n < 4; n++) {
        readers.emplace_back([&, oid = n % 2 ? A : B, n] {
            while (!ends) {
                // Two of them go to whoever says that it leads: one that is cut off does so for a while.
                Server* to = g.servers[pick(g.servers.size())].get();
                if (n < 2) for (auto& x: g.servers) if (x->leads(oid) && (!to->leads(oid) || pick(2))) to = x.get();
                Server& s = *to;
                if (!s.up() || s.closing || s.quiets || !s.usable(oid)) {
                    pass(2ms);
                    continue;
                }
                s.busy++;
                s.reading++;
                std::optional<Database> own(s.db(oid).session());
                size_t seen = 0;
                for (int i = 0; i < 20 && !s.closing && !s.quiets && !ends; i++) {
                    bool leads = s.leads(oid);
                    const size_t known = told.size();
                    const std::set<int> before = seen_by_all[oid];
                    std::set<int> ids;
                    auto q = own->prepare("select id from t where id < 1000000");
                    Expected<bool> r = q ? q->step() : std::unexpected(std::move(q.error()));
                    leads &= s.leads(oid);          // if the lead was lost before the snapshot, it is a read on a server that follows
                    for (; r && *r; r = q->step()) ids.insert(std::stoi(*format(q->column(0))));
                    reads++;
                    if (!r) {
                        lost_leads += state(r.error()) == "40001";
                        if (state(r.error()) != "40001") fails(s, r.error(), old);
                        continue;
                    }
                    if (ids.size() < seen) old.push_back(std::format("server {} showed {} rows and then {}", s.id, seen, ids.size()));
                    seen = ids.size();
                    seen_by_all[oid].insert(ids.begin(), ids.end());
                    if (!leads) {
                        pass(1ms);
                        if (n < 2) break;
                        continue;
                    }
                    led_reads++;
                    for (const int id: lacks(before, ids)) old.push_back(std::format("server {} led, and did not show {}, which somebody had seen", s.id, id));
                    for (size_t k = 0; k < known; k++) {
                        if (told[k].oid == oid && told[k].what == "ok" && !ids.contains(told[k].id)) {
                            old.push_back(std::format("server {} led, and did not show {}", s.id, told[k].id));
                        }
                    }
                    pass(std::chrono::milliseconds(pick(5)));
                }
                own.reset();
                s.busy--;
                s.reading--;
            }
        });
    }
    // A place that the leader names covers what anybody was told of before, and whoever waited for it on any server sees that (RL15).
    size_t waited = 0, in_vain = 0;
    for (int n = 0; n < 2; n++) {
        readers.emplace_back([&, oid = n % 2 ? A : B] {
            const auto one = [&](Server& s, auto&& fn) {
                s.busy++, s.reading++;
                {
                    Database own = s.db(oid).session();
                    fn(own);
                }
                s.busy--, s.reading--;
            };
            const auto usable = [&](Server& s) { return s.up() && !s.closing && !s.quiets && s.usable(oid); };
            const auto value = [](Database& db, const std::string& text) -> Expected<std::string> {
                LOGOS_TRY(auto q, db.prepare(text));
                LOGOS_TRY(const bool row, q.step());
                return row ? format(q.column(0)).value_or("") : "";
            };
            while (!ends) {
                pass(1ms);
                Server* const l = g.leader(oid);
                if (!l || !usable(*l)) continue;
                const size_t known = told.size();
                std::string place;
                one(*l, [&](Database& db) {
                    auto r = value(db, "select pg_current_wal_lsn()");
                    if (r) place = *r;
                    else if (state(r.error()) != "40001" && state(r.error()) != "55000") fails(*l, r.error(), old);
                });
                Server& s = *g.servers[pick(g.servers.size())];
                if (place.empty() || !usable(s)) continue;
                one(s, [&](Database& db) {
                    auto r = value(db, std::format("wait for lsn '{}' with (timeout '400ms', no_throw)", place));
                    if (!r || *r != "success") {
                        if (!r && state(r.error()) != "40001") fails(s, r.error(), old);
                        in_vain++;
                        return;
                    }
                    std::set<int> ids;
                    auto q = db.prepare("select id from t where id < 1000000");
                    Expected<bool> more = q ? q->step() : std::unexpected(std::move(q.error()));
                    for (; more && *more; more = q->step()) ids.insert(std::stoi(*format(q->column(0))));
                    if (!more) return;
                    waited++;
                    for (size_t k = 0; k < known; k++) {
                        if (told[k].oid == oid && told[k].what == "ok" && !ids.contains(told[k].id)) {
                            old.push_back(std::format("server {} was waited for up to {}, and did not show {}", s.id, place, told[k].id));
                        }
                    }
                });
            }
        });
    }
    // Whoever reads with follower_reads = fresh, on any server, sees all that anybody was told of before (RL15).
    size_t fresh = 0, nobody = 0;
    for (int n = 0; n < 2; n++) {
        readers.emplace_back([&, oid = n % 2 ? A : B] {
            while (!ends) {
                pass(1ms);
                Server& s = *g.servers[pick(g.servers.size())];
                if (!s.up() || s.closing || s.quiets || !s.usable(oid)) continue;
                s.busy++, s.reading++;
                {
                    Database db = s.db(oid).session();
                    if (auto r = db.exec("set follower_reads = fresh; set statement_timeout = 400"); !r) old.push_back(to_string(r.error()));
                    for (int i = 0; i < 5 && !s.closing && !s.quiets && !ends; i++) {
                        const size_t known = told.size();
                        const std::set<int> before = seen_by_all[oid];
                        std::set<int> ids;
                        auto q = db.prepare("select id from t where id < 1000000");
                        Expected<bool> r = q ? q->step() : std::unexpected(std::move(q.error()));
                        for (; r && *r; r = q->step()) ids.insert(std::stoi(*format(q->column(0))));
                        if (!r) {
                            const std::string why = state(r.error());
                            if (why != "40001" && why != "57P03" && why != "57014") fails(s, r.error(), old);
                            nobody++;
                            continue;
                        }
                        fresh++;
                        seen_by_all[oid].insert(ids.begin(), ids.end());
                        for (const int id: lacks(before, ids)) old.push_back(std::format("server {} was asked for what is fresh, and did not show {}, which somebody had seen", s.id, id));
                        for (size_t k = 0; k < known; k++) {
                            if (told[k].oid == oid && told[k].what == "ok" && !ids.contains(told[k].id)) {
                                old.push_back(std::format("server {} was asked for what is fresh, and did not show {}", s.id, told[k].id));
                            }
                        }
                    }
                }
                s.busy--, s.reading--;
            }
        });
    }
    const LetGo let_go{g, ends, {&writers, &readers}};
    // ---- Servers that come and go (docs/group-servers-design.md, 10). What the test remembers is who has lost his machine; the rest is in the group's list.
    std::set<uint64_t> gone;                        // in the list, and never there again
    std::map<std::string, int> moved;
    const auto at = [&](uint64_t n) -> Server* { const auto it = std::ranges::find(g.servers, n, [](auto& x) { return x->id; }); return it == g.servers.end() ? nullptr : it->get(); };
    const auto quiet = [&](Server& s, bool now = false) {
        s.quiets = true;
        if (!now) s.closing = true;
        const bool is = until([&] { return now ? !s.reading : !s.busy; });
        if (!now) s.closing = false;
        REQUIRE(is);
    };
    // A process that is killed, and its machine with it.
    const auto lose = [&](Server& s) {
        quiet(s, true);
        s.kill(false);
        gone.insert(s.id);
    };
    // It may have been removed from the group just before it was stopped.
    const auto opens = [&](Server& s) {
        auto r = s.open();
        if (r) return;
        INFO(to_string(r.error()));
        CHECK((moves && to_string(r.error()).contains("was removed from its group")));
        g.net.removed(s.id, {});
        s.dbs.clear();
        s.copies.reset();
        moved["removed"]++;
    };
    const auto tidy = [&](Server& s) {
        if (!s.up() || s.closing) return;
        const auto st = s.copies->status();
        if (st.removed) {
            quiet(s);
            s.stop();
            opens(s);
            CHECK_FALSE(s.up());
        }
        else if (st.trouble.contains("has had a vote in the group")) {
            lose(s);
            moved["had a vote"]++;
        }
    };
    // One step, whatever the last one came to.
    const auto move = [&](bool settles) {
        for (size_t i = 0; i < g.servers.size(); i++) tidy(*g.servers[i]);
        Server* const l = g.leader(A);
        if (!l || l->copies->status().leader != l->id) return;
        const GroupServers list = l->copies->servers();
        const Ids have = votes(*l);
        uint64_t comes = 0, goes = 0;
        Ids stay;
        for (const auto& [id, one]: list.all) {
            if (one.goes) goes = id;
            else if (!have.contains(id)) comes = id;
            else stay.insert(id);
        }
        const auto told = [&](const std::string& what, const ServersChange& c) { moved[what + (changed(*l, c).size() == 5 ? ": refused or unknown" : "")]++; };
        if (comes) {
            Server* const n = at(comes);
            if (!n && !gone.contains(comes)) {
                if (pick(2) || settles) g.comes(comes, list, l->with);
            }
            else if (gone.contains(comes) || (!settles && !pick(12))) told("taken back", {.goes = comes});
            else if (!settles && n->up() && !n->closing && !pick(4)) {
                // Its directory is lost. It may have got its vote this very moment.
                quiet(*n, true);
                n->kill(false);
                n->dir = Dir();
                must(n->open());
                n->quiets = false;
                moved["begins once more"]++;
            }
            return;
        }
        if (goes) return;
        if (const auto lost = std::ranges::find_if(gone, [&](uint64_t id) { return stay.contains(id); }); lost != gone.end()) {
            told("lost and replaced", {.comes = host(pick(2) ? *lost : list.highest + 1), .goes = *lost});
            return;
        }
        if (settles) return;
        const uint64_t any = *std::next(stay.begin(), ptrdiff_t(pick(stay.size())));
        switch (pick(4)) {
            case 0: if (stay.size() < 5) told("comes", {.comes = host(list.highest + 1)}); break;
            case 1: if (stay.size() > 3) told("goes", {.goes = any}); break;
            case 2: told("replaced", {.comes = host(list.highest + 1), .goes = any}); break;
            default:
                // The machine of one is gone, and no other one is meanwhile.
                if (Server* const s = at(any); stay.size() > 2 && s->up() && !s->closing && !s->quiets && std::ranges::all_of(stay, [&](uint64_t id) { return at(id)->sound(A) && at(id)->sound(B); })) {
                    lose(*s);
                    moved["lost"]++;
                }
        }
    };
    // A server is killed only when no session of it is in the middle of a statement: these are of this thread.
    const auto end = Clock::now() + std::chrono::seconds(longer ? std::atoi(longer) : 3);
    // On a machine that is full all of it takes longer.
    size_t compared = 0, agreed = 0;
    std::set<std::string> differ;             // no copy does
    const auto few = [&] { return waited <= 20 || fresh <= 20 || led_reads <= 20 || commits <= 20 || compared < 4 || agreed < 4 || (moves && moved["removed"] < 2); };
    while (Clock::now() < end || (few() && Clock::now() < end + 60s)) {
        pass(std::chrono::milliseconds(20 + pick(150)));
        if (moves) move(false);
        Server& s = *g.servers[pick(g.servers.size())];
        if (!s.up()) continue;
        if (Server* const l = g.leader(pick(2) ? A : B); l && !l->closing && !l->quiets && pick(2)) {
            l->busy++;
            for (const uint32_t oid: {A, B}) if (l->leads(oid) && !l->closing && l->dbs.at(oid).copy->compare(next)) compared++;
            l->busy--;
        }
        for (auto& x: g.servers) if (x->up()) for (const auto& [oid, r]: x->copies->status().compared) {
            agreed += r.enough;
            if (!r.others.empty()) differ.insert(std::format("database {} after {} on server {}", oid, r.number, x->id));
        }
        switch (pick(moves ? 9 : 6)) {
            case 6: case 7: case 8: break;
            case 5: {
                // A bad block, which nobody here reads: it goes on till it has a copy.
                const uint32_t oid = pick(2) ? A : B;
                if (s.dbs.contains(oid) && s.sound(oid) && !s.closing) CopyAccess::of(*s.dbs.at(oid).copy).st().meet_damage("a bad block");
                break;
            }
            case 4: {
                const uint32_t oid = pick(2) ? A : B;
                if (!s.dbs.contains(oid) || !s.sound(oid) || s.closing) break;
                s.quiets = true;
                s.sicken(oid);
                pass(std::chrono::milliseconds(pick(200)));
                // One that lacks more than the others have gets their state.
                if (s.closing || !s.dbs.at(oid).copy || !s.heal(oid)) s.copies->give_up(oid, "it can't be opened again");
                s.quiets = false;
                break;
            }
            case 0: {
                s.quiets = true;
                REQUIRE(until([&] { return !s.reading; }));
                s.kill();
                s.quiets = false;
                pass(std::chrono::milliseconds(pick(200)));
                const uint32_t oid = pick(2) ? A : B;
                // The two others have all databases, and no need of a state: nobody can help if each server lacks something else.
                uint64_t from = 0;
                for (auto& x: g.servers) if (x->up()) from = std::max(from, x->copies->status().kept);
                const bool others = std::ranges::all_of(g.servers, [&](auto& x) {
                    return x.get() == &s || (x->sound(A) && x->sound(B) && !x->closing && x->copies->status().last >= from);
                });
                if (others && !fs::exists(s.dir.path / "incoming") && !pick(3)) fs::remove(s.dir.file(oid));
                opens(s);
                break;
            }
            case 1: g.net.cut(s.id); pass(std::chrono::milliseconds(pick(400))); g.net.heal(); break;
            case 2:
                s.closing = s.quiets = true;
                REQUIRE(until([&] { return !s.busy; }));
                s.closing = false;
                s.stop();
                s.quiets = false;
                opens(s);
                break;
            default: {
                // All writers wait for the one that is cut off. The next one commits something while the first still says that it leads.
                const uint32_t oid = pick(2) ? A : B;
                Server* const l = g.leader(oid);
                if (!l) break;
                g.net.cut(l->id);
                Server* now = nullptr;
                (void)until([&] { now = g.leader(oid); return now && now != l; }, 1s);
                if (now && now != l && !now->closing) {
                    now->busy++;
                    const int id = next;
                    next += 2;
                    const std::string r = tried(now->db(oid), std::format("insert into t values ({}, 'a'), ({}, 'b')", id, id + 1));
                    told.push_back({oid, id, r});
                    now->busy--;
                    overlaps += r == "ok" && l->leads(oid);
                    pass(20ms);
                }
                g.net.heal();
            }
        }
    }
    g.net.bad = 0;
    bool well = until([&] { return g.leader(A) && g.leader(B); });
    if (moves) {
        // A list that was confirmed is carried out, and all go by it (SE3, SE4).
        const auto settled = [&] {
            Server* const l = g.leader(A);
            if (!l) return false;
            const GroupServers list = l->copies->servers();
            const auto st = l->copies->status();
            Ids ids;
            for (const auto& [id, one]: list.all) if (!one.goes) ids.insert(id);
            return st.leader == l->id && st.waits_for.empty() && votes(*l) == ids && list.all.size() == ids.size() &&
                   std::ranges::all_of(ids, [&](uint64_t id) { return at(id) && at(id)->up() && !at(id)->closing && at(id)->copies->servers() == list; }) &&
                   std::ranges::all_of(g.servers, [&](auto& x) { return ids.contains(x->id) || !x->up(); });
        };
        const auto till = Clock::now() + 60s;
        while (!settled() && Clock::now() < till) {
            move(true);
            pass(20ms);
        }
        if (!settled()) {
            if (Server* const l = g.leader(A)) UNSCOPED_INFO("waits for: " << l->copies->status().waits_for);
            for (const uint64_t id: gone) UNSCOPED_INFO("gone: " << id);
            well = false;
        }
    }
    for (const auto& [what, n]: moved) UNSCOPED_INFO(what << ": " << n);
    ends = true;
    for (auto& w: writers) (void)w.join();
    for (auto& r: readers) (void)r.join();
    INFO(g.tell(A) << g.tell(B));
    REQUIRE(well);
    INFO(reads << " reads, " << led_reads << " where it was led, " << lost_leads << " lost the lead, " << overlaps << " commits beside an old leader, " << waited << " places reached, "
              << in_vain << " not, " << fresh << " fresh reads, " << nobody << " got none");
    if (moves) CHECK(moved["removed"] > 1);
    CHECK(differ == std::set<std::string>());
    CHECK(compared > 3);
    CHECK(agreed > 3);
    CHECK(waited > 20);
    CHECK(fresh > 20);
    CHECK(old == std::vector<std::string>());
    CHECK(led_reads > 20);
    INFO(told.size() << " transactions, " << commits << " told that they are there");
    CHECK(commits > 20);
    for (const uint32_t oid: {A, B}) {
        g.same(oid);
        std::set<int> ids;
        {
            // The lead may go to another server once more.
            REQUIRE(until([&] {
                ids.clear();
                auto q = g.led(oid).db(oid).prepare("select id from t");
                Expected<bool> r = q ? q->step() : std::unexpected(std::move(q.error()));
                for (; r && *r; r = q->step()) ids.insert(std::stoi(*format(q->column(0))));
                if (!r) CHECK(state(r.error()) == "40001");
                return bool(r);
            }));
        }
        for (const Told& t: told) {
            if (t.oid != oid) continue;
            INFO("transaction " << t.id << " was told " << t.what);
            CHECK(ids.contains(t.id) == ids.contains(t.id + 1));
            if (t.what == "ok") CHECK(ids.contains(t.id));
            else if (t.what != "40003") CHECK_FALSE(ids.contains(t.id));
            ids.erase(t.id);
            ids.erase(t.id + 1);
        }
        CHECK(ids.empty());
    }
}
