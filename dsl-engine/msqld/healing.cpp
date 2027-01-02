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

// A database whose disk failed is opened again when the disk works (docs/self-healing-design.md, 4).

#include "server.hpp"

#include <memoria/reactor/reactor.hpp>
#include <memoria/sql/types.hpp>
#include <memoria/store/device/disk_probe.hpp>

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <format>
#include <set>

namespace memoria::msqld {

namespace {

using Steady = std::chrono::steady_clock;
using std::chrono::seconds;

constexpr seconds LongestPause{60};
constexpr int Tries = 3;                // then another server is asked for the database, if there is one

const std::string Ends = "terminating connection: the database is opened again after an error of its disk";

template <typename Fn>
auto on(int cpu, Fn&& fn) -> decltype(fn())
{
    if (reactor::engine().cpu() == cpu) return fn();
    return reactor::engine().run_at(cpu, std::forward<Fn>(fn));
}

bool of_disk(const Error& e)
{
    const auto state = sql::sqlstate(e);
    return state == "58030" || state == "53100";
}

std::optional<int64_t> micros(std::chrono::system_clock::time_point t)
{
    constexpr int64_t since_1970 = 946'684'800'000'000;
    return std::chrono::duration_cast<std::chrono::microseconds>(t.time_since_epoch()).count() - since_1970;
}

std::optional<int64_t> in_time(Steady::time_point t)
{
    return micros(std::chrono::system_clock::now() + std::chrono::duration_cast<std::chrono::system_clock::duration>(t - Steady::now()));
}

// A copy would not fit either.
bool is_full(const std::string& of)
{
    std::error_code ec;
    const auto room = std::filesystem::space(std::filesystem::path(of).parent_path(), ec);
    return !ec && room.available < (uint64_t(64) << 20);
}

template <typename Fn>
auto aside(Fn&& fn) { return reactor::engine().run_in_thread_pool(std::forward<Fn>(fn)); }

}   // namespace

void Server::Sick::begin(std::string what)
{
    tries = opens = 0;
    since = std::chrono::system_clock::now();
    sick_from = Steady::now();
    next = sick_from + pause;
    why = std::move(what);
}

// Each second: who takes no writers, and whose time has come.
void Server::look_after_disks()
{
    const auto now = Steady::now();
    const auto sick = [&](uint32_t oid, const std::string& name, const std::string& path, const std::string& why) {
        if (why.empty()) return;
        std::lock_guard lk(dbs_mutex_);
        Sick& s = sick_[oid];
        if (!s.why.empty()) return;
        // Soon after it was healed: each time later.
        const bool soon = s.healed && now - s.well_from < LongestPause;
        s.again = soon ? s.again + 1 : 0;
        s.pause = soon ? std::min(seconds(1 << std::min(s.again - 1, 10)), LongestPause) : seconds(0);
        s.name = name;
        s.path = path;
        s.closed = false;
        s.begin(why);
        std::fprintf(stderr, "msqld: %s takes no writers, and is opened again when its disk works: %s\n", called(oid, name).c_str(), why.c_str());
    };
    if (cluster_) {
        sick(SystemDatabase, {}, (std::filesystem::path(options_.data) / "global" / "catalog.mdb").string(), on(main_, [&]() -> std::string {
            if (!group_) return cluster_->writers_refused();
            const auto s = cluster_copy_ ? cluster_copy_->status() : sql::Copy::Status{};
            return s.sick ? s.stopped : std::string();
        }));
    }
    for (const auto& h: hosts()) {
        if (h->path.empty() || !serves(*h)) continue;
        sick(h->oid, h->name, h->path, on(h->home, [&]() -> std::string {
            if (!h->db) return {};
            if (!h->copy) return h->db->writers_refused();
            const auto s = h->copy->status();
            return s.sick ? s.stopped : std::string();
        }));
    }
    look_at_damage();
    look_after_copies();
    const auto due = whose_time_has_come();
    if (due.empty() || heals_.exchange(true)) return;
    if (healer_.joinable()) (void)healer_.join();
    healer_ = fibers::fiber(fibers::attributes{"msqld healer", 8u << 20}, [this, due] {
        for (const uint32_t oid: due) {
            if (stopping_) break;
            if (oid == SystemDatabase && many()) heal_system();
            else heal(oid);
        }
        heals_ = false;
    });
}

// Blocks that are bad on the disk. A server alone has nothing to mend them with; in a group the database's copy comes.
void Server::look_at_damage()
{
    std::map<uint32_t, std::string> now;
    const auto look = [&](uint32_t oid, const std::string& name, int home, const auto& db, const std::shared_ptr<sql::Copy>& copy) {
        std::string why = on(home, [&] { return copy ? copy->status().damaged : db ? db->damaged() : std::string(); });
        if (why.empty()) return;
        bool said;
        {
            std::lock_guard lk(dbs_mutex_);
            said = damaged_.contains(oid);
        }
        if (!said && !group_) std::fprintf(stderr, "msqld: %s is damaged, and what needs that block fails; the rest is served: %s\n", called(oid, name).c_str(), why.c_str());
        now[oid] = std::move(why);
    };
    if (cluster_) look(SystemDatabase, {}, main_, cluster_, cluster_copy_);
    for (const auto& h: hosts()) if (!h->path.empty() && serves(*h)) look(h->oid, h->name, h->home, h->db, h->copy);
    std::lock_guard lk(dbs_mutex_);
    damaged_ = std::move(now);
}

std::string Server::called(uint32_t oid, const std::string& name) const
{
    return oid == SystemDatabase && many() ? "the system database" : "database " + (name.empty() ? options_.db : name);
}

// Without the system database nobody logs in, and the others are opened with it.
std::vector<uint32_t> Server::whose_time_has_come() const
{
    const auto now = Steady::now();
    std::lock_guard lk(dbs_mutex_);
    std::vector<uint32_t> r;
    if (const auto s = sick_.find(SystemDatabase); many() && s != sick_.end() && !s->second.why.empty()) {
        if (s->second.next <= now) r.push_back(SystemDatabase);
        return r;
    }
    for (const auto& [oid, s]: sick_) if (!s.why.empty() && s.next <= now) r.push_back(oid);
    return r;
}

Expected<void> Server::patiently(const std::string& what, int tries, const std::function<Expected<void> ()>& fn)
{
    const auto told = [&](std::string why) {
        std::lock_guard lk(dbs_mutex_);
        placing_ = std::move(why);
    };
    seconds pause(1);
    for (int n = 1;; n++) {
        auto r = fn();
        if (r) {
            if (n > 1) std::fprintf(stderr, "msqld: done at the try %d, what failed before: %s\n", n, what.c_str());
            told({});
            return r;
        }
        const std::string why = sql::sql_message(r.error());
        const bool again = of_disk(r.error()) && n != tries && !stopping_;
        if (n == 1 || !again) std::fprintf(stderr, "msqld: %s%s: %s\n", what.c_str(), again ? ", and it is tried again" : "", why.c_str());
        told(again ? what + ": " + why : std::string());
        if (!again) return r;
        for (const auto till = Steady::now() + pause; !stopping_ && Steady::now() < till;) fibers::this_fiber::sleep_for(std::chrono::milliseconds(50));
        pause = std::min(pause * 2, LongestPause);
    }
}

void Server::end_healing()
{
    if (healer_.joinable()) (void)healer_.join();
    if (comparer_.joinable()) (void)comparer_.join();
}

// What nobody else opens or closes databases with, when the sessions of `these` have ended. Not held while they do: one of them may be waiting for it.
std::unique_lock<fibers::mutex> Server::without_sessions(const std::vector<std::shared_ptr<Hosted>>& these)
{
    for (int i = 0; !stopping_; i++) {
        std::unique_lock one(group_ ? replacing_ : ddl_);
        bool left = false;
        {
            std::lock_guard lk(dbs_mutex_);
            for (const auto& h: these) {
                h->closed = true;
                left |= !h->pids.empty();
            }
        }
        if (!left) return one;
        one.unlock();
        if (i % 100 == 0) for (const auto& h: these) end_all(*h, Ends);
        fibers::this_fiber::sleep_for(std::chrono::milliseconds(10));
    }
    return {};
}

void Server::begins_closed(uint32_t key, const std::string& name, const std::string& path, const Error& e)
{
    const bool damaged = error_code(e) == ErrorCode::CORRUPT_DATA;
    const std::string why = sql::sql_message(e);
    std::fprintf(stderr, "msqld: database %s can't be opened%s, and the others are served: %s\n", name.c_str(), damaged ? "" : " yet", why.c_str());
    std::lock_guard lk(dbs_mutex_);
    Sick& s = sick_[key];
    s.name = name;
    s.path = path;
    s.closed = true;
    s.pause = seconds(1);
    s.begin(why);
    if (damaged) s.next = Sick::Never;
}

std::optional<std::string> Server::why_damaged(std::string_view name) const
{
    std::lock_guard lk(dbs_mutex_);
    for (const auto& [oid, s]: sick_) if (s.damaged() && s.name == name) return s.why;
    return std::nullopt;
}

// Owners and settings of one that is closed are not for another one.
uint32_t Server::free_oid() const
{
    uint32_t r = 16384;
    for (const auto& [n, h]: dbs_) r = std::max(r, h->oid + 1);
    for (const auto& [oid, s]: sick_) if (s.closed && oid < UnknownOid) r = std::max(r, oid + 1);
    if (cluster_) for (const uint32_t known: cluster_->cluster_databases()) r = std::max(r, known + 1);
    return r;
}

std::vector<std::string> Server::closed_names() const
{
    std::lock_guard lk(dbs_mutex_);
    std::set<std::string> r;
    for (const auto& [oid, s]: sick_) if (s.closed && oid != SystemDatabase && !dbs_.contains(s.name)) r.insert(s.name);
    for (const auto& [oid, name]: not_here_) r.insert(name);
    return {r.begin(), r.end()};
}

// With ddl_.
Expected<bool> Server::drop_damaged(const std::string& name)
{
    if (const auto ec = remove_files(name, file_of(name))) {
        return sql::sql_error_detail("58030", std::format("could not drop database \"{}\": {}", name, ec.message()), "Its file is there.");
    }
    std::lock_guard lk(dbs_mutex_);
    std::erase_if(sick_, [&](const auto& s) { return s.second.damaged() && s.second.name == name; });
    return true;
}

void Server::later(uint32_t oid, const std::string& why)
{
    std::lock_guard lk(dbs_mutex_);
    Sick& s = sick_[oid];
    if (s.why.empty()) {
        if (!s.closed) return;          // it came from another server meanwhile
        s.pause = seconds(0);
        s.begin(why);                   // it was closed with the system database
    }
    s.pause = std::clamp(s.pause * 2, seconds(1), LongestPause);
    s.next = Steady::now() + s.pause;
    s.why = why;
}

void Server::has_come(uint32_t oid)
{
    std::lock_guard lk(dbs_mutex_);
    const auto it = sick_.find(oid);
    if (it == sick_.end()) return;
    it->second.why.clear();
    it->second.closed = false;
    it->second.opens = it->second.again = 0;
}

void Server::is_well(uint32_t oid)
{
    std::lock_guard lk(dbs_mutex_);
    const auto it = sick_.find(oid);
    if (it == sick_.end() || it->second.why.empty()) return;
    Sick& s = it->second;
    s.why.clear();
    s.closed = false;
    s.healed++;
    s.well_from = Steady::now();
    s.healed_at = std::chrono::system_clock::now();
    std::fprintf(stderr, "msqld: %s was opened again, %.1f s after the error and at the try %d\n", called(oid, s.name).c_str(),
                 std::chrono::duration<double>(s.well_from - s.sick_from).count(), s.tries);
}

// Another server gives it. False: there is none, or it may still be opened here.
bool Server::gives_up(uint32_t oid, const std::string& why, bool anyhow, bool useless)
{
    if (!group_ || group_->copies->servers().all.size() < 2) return false;
    {
        std::lock_guard lk(dbs_mutex_);
        Sick& s = sick_[oid];
        if (!anyhow && ((s.again < Tries && s.opens < Tries) || is_full(s.path))) return false;
        s.why.clear();
        s.opens = s.again = 0;
        // Of a closed one the file stays its own until another comes: a DROP needs it (closed_file()).
    }
    group_->copies->give_up(oid, why, useless);
    return true;
}

// Its file, with a session of nobody. In a group it goes on with what its file lacks.
Expected<std::shared_ptr<Hosted>> Server::open_again(const std::string& name, std::string path, uint32_t oid)
{
    namespace fs = std::filesystem;
    std::error_code ec;
    if (many() && path != file_of(name)) {          // a RENAME that the disk cut short
        if (fs::exists(path, ec) && !fs::exists(file_of(name), ec)) {
            fs::rename(path, file_of(name), ec);
            if (ec) return make_error(ErrorCode::IO, "{}: {}", path, ec.message());
            LOGOS_TRY_VOID(names_changed());
        }
        path = file_of(name);
    }
    if (!fs::exists(path, ec)) return make_error(ec ? ErrorCode::IO : ErrorCode::CORRUPT_DATA, "{} is not there", path);      // it is not to be made anew
    if (group_) {
        LOGOS_TRY(auto h, host_copy(name, path, oid, Attach::again));
        if (auto r = group_->copies->opened_again(oid, h->copy); !r) {
            unhost(*h);
            return std::unexpected(std::move(r.error()));
        }
        return h;
    }
    LOGOS_TRY(auto h, host(name, path, 0));
    if (oid < UnknownOid) return h;
    // Now its OID is known. Another one may have got it meanwhile.
    const uint32_t was = h->oid;
    uint32_t next = 0;
    {
        std::lock_guard lk(dbs_mutex_);
        const auto other = sick_.find(was);
        if (std::ranges::any_of(dbs_, [&](const auto& d) { return d.second->oid == was; }) || (other != sick_.end() && other->second.closed)) next = free_oid();
    }
    if (next) {
        unhost(*h);
        LOGOS_TRY(h, host(name, path, next));
        std::fprintf(stderr, "msqld: database %s had the OID %u of another, now %u\n", name.c_str(), was, h->oid);
    }
    std::lock_guard lk(dbs_mutex_);
    auto known = sick_.extract(oid);
    known.key() = h->oid;
    sick_.erase(h->oid);
    sick_.insert(std::move(known));
    return h;
}

void Server::heal(uint32_t oid)
{
    std::shared_ptr<Hosted> h = hosted(oid);
    std::string name, path, why;
    {
        std::lock_guard lk(dbs_mutex_);
        const auto it = sick_.find(oid);
        if (it == sick_.end()) return;
        Sick& s = it->second;
        s.tries++;
        name = s.name, path = s.path, why = s.why;
    }
    if (auto r = aside([&] { return store::probe_disk(path); }); !r) return later(oid, to_string(r.error()));
    if (gives_up(oid, why, false)) return;
    if (!aside([&] { return store::reads_the_disk(path); })) {
        if (!gives_up(oid, why, true)) later(oid, why + "; what the kernel has of the file may not be on the disk: msqld is to be started again");
        return;
    }
    const auto one = h ? without_sessions({h}) : std::unique_lock(group_ ? replacing_ : ddl_);
    if (!one) return;
    if (h != hosted(oid)) {
        // It was dropped meanwhile, or opened by somebody else.
        std::lock_guard lk(dbs_mutex_);
        if (const auto it = sick_.find(oid); it != sick_.end()) it->second.why.clear();
        return;
    }
    if (h) close_sick(h);
    auto again = open_again(name, path, oid);
    if (!again) {
        const std::string text = sql::sql_message(again.error());
        {
            std::lock_guard lk(dbs_mutex_);
            sick_[oid].opens++;
        }
        if (std::error_code ec; !group_ && many() && error_code(again.error()) == ErrorCode::CORRUPT_DATA && std::filesystem::exists(path, ec)) return begins_closed(oid, name, path, again.error());
        if (group_ && gives_up(oid, text, !of_disk(again.error()), error_code(again.error()) == ErrorCode::CORRUPT_DATA)) return;
        std::fprintf(stderr, "msqld: %s can't be opened again: %s\n", called(oid, name).c_str(), text.c_str());
        return later(oid, text);
    }
    serve_again(*again);
    divide_caches();
}

// Out of everybody's reach: it has no file open then.
void Server::close_sick(const std::shared_ptr<Hosted>& h)
{
    {
        std::lock_guard lk(dbs_mutex_);
        Sick& s = sick_[h->oid];
        s.name = h->name;
        s.path = h->path;
        s.closed = true;
    }
    if (group_) {
        not_here(h->oid, h->name);
        return unhost_copy(h, Ends);
    }
    {
        std::lock_guard lk(dbs_mutex_);
        if (single_ == h) single_.reset();
        else dbs_.erase(h->name);
    }
    unhost(*h);
}

void Server::serve_again(const std::shared_ptr<Hosted>& h)
{
    if (group_) run_copy(h);
    else start_actors(h);
    {
        std::lock_guard lk(dbs_mutex_);
        h->closed = false;
        sick_[h->oid].closed = false;
        if (many()) dbs_[h->name] = h;
        else single_ = h;
        not_here_.erase(h->oid);
        sick_[h->oid].opens = 0;
    }
    is_well(h->oid);
}

// All databases have a session of it, so they are closed and opened with it, in the order of a start.
void Server::heal_system()
{
    const std::string path = (std::filesystem::path(options_.data) / "global" / "catalog.mdb").string();
    std::string why;
    {
        std::lock_guard lk(dbs_mutex_);
        Sick& s = sick_[SystemDatabase];
        s.tries++;
        why = s.why;
    }
    if (auto r = aside([&] { return store::probe_disk(path); }); !r) return later(SystemDatabase, to_string(r.error()));
    if (gives_up(SystemDatabase, why, false)) return;
    if (!aside([&] { return store::reads_the_disk(path); })) {
        if (!gives_up(SystemDatabase, why, true)) later(SystemDatabase, why + "; what the kernel has of the file may not be on the disk: msqld is to be started again");
        return;
    }
    std::vector<std::shared_ptr<Hosted>> all;
    std::unique_lock<fibers::mutex> one;
    do {
        one = {};
        all = hosts();
        one = without_sessions(all);
        if (!one) return;
    } while (hosts() != all);
    for (const auto& h: all) close_sick(h);
    on(main_, [&] { close_cluster(); return 0; });
    struct Closed {
        uint32_t oid;
        std::string name, path;
    };
    std::vector<Closed> closed;
    {
        std::lock_guard lk(dbs_mutex_);
        // One that was never open waits for its own time.
        for (const auto& [oid, s]: sick_) if (oid != SystemDatabase && oid < UnknownOid && s.closed && !s.damaged()) closed.push_back({oid, s.name, s.path});
    }
    std::vector<std::shared_ptr<Hosted>> opened;
    const auto open_others = [&] {
        for (const auto& c: closed) {
            auto h = open_again(c.name, c.path, c.oid);
            if (h) {
                opened.push_back(std::move(*h));
                continue;
            }
            const std::string text = sql::sql_message(h.error());
            std::fprintf(stderr, "msqld: %s can't be opened again: %s\n", called(c.oid, c.name).c_str(), text.c_str());
            if (!group_ || !gives_up(c.oid, text, !of_disk(h.error()), error_code(h.error()) == ErrorCode::CORRUPT_DATA)) later(c.oid, text);
        }
    };
    std::error_code ec;
    Expected<void> r{};
    if (!std::filesystem::exists(path, ec)) r = make_error(ec ? ErrorCode::IO : ErrorCode::CORRUPT_DATA, "{} is not there", path);
    if (r && !group_) {
        // A database says what became of a commit that is in both.
        open_others();
        std::lock_guard lk(dbs_mutex_);
        for (const auto& h: opened) {
            h->closed = true;
            dbs_[h->name] = h;
        }
    }
    if (r) r = open_cluster();
    if (r && group_) {
        r = attach_cluster(Attach::again);
        if (r) r = group_->copies->opened_again(SystemDatabase, cluster_copy_);
    }
    if (!r) {
        const std::string text = sql::sql_message(r.error());
        for (const auto& h: opened) close_sick(h);
        close_cluster();
        {
            std::lock_guard lk(dbs_mutex_);
            sick_[SystemDatabase].opens++;
        }
        if (group_ && gives_up(SystemDatabase, text, !of_disk(r.error()))) return;
        std::fprintf(stderr, "msqld: %s can't be opened again: %s\n", called(SystemDatabase, {}).c_str(), text.c_str());
        return later(SystemDatabase, text);
    }
    if (group_) {
        run_copy(nullptr);
        open_others();
    }
    {
        std::lock_guard lk(dbs_mutex_);
        sick_[SystemDatabase].opens = 0;
    }
    is_well(SystemDatabase);
    for (const auto& h: opened) serve_again(h);
    divide_caches();
}

// No session of it is left but the group's.
void Server::close_cluster()
{
    if (!cluster_) return;
    if (cluster_copy_) cluster_copy_->stop();
    if (cluster_copying_.joinable()) (void)cluster_copying_.join();
    for (int cpu = 0; cpu < cpus_; cpu++) reactor::engine().run_at_v(cpu, [&] { cluster_->close_thread_reads_of(); });
    std::shared_ptr<sql::Copy> copy;
    std::shared_ptr<sql::Database> store;
    {
        const std::lock_guard lk(cluster_mutex_);
        copy.swap(cluster_copy_);
        store.swap(cluster_);
    }
    copy.reset();           // it has a session
    store.reset();
}

std::string Server::closed_file(uint32_t oid) const
{
    std::lock_guard lk(dbs_mutex_);
    const auto it = sick_.find(oid);
    return it != sick_.end() && it->second.closed ? it->second.path : std::string();
}

bool Server::is_closed(std::string_view name) const
{
    if (many() && why_damaged(name)) return false;      // who logs in is told more
    std::lock_guard lk(dbs_mutex_);
    if (!many()) return !single_ || single_->closed;
    const auto sick = [&](uint32_t oid) { const auto it = sick_.find(oid); return it != sick_.end() && !it->second.why.empty(); };
    if (const auto it = dbs_.find(std::string(name)); it != dbs_.end()) return it->second->closed && (sick(it->second->oid) || sick(SystemDatabase));
    return std::ranges::any_of(sick_, [&](const auto& s) { return s.second.closed && s.second.name == name; });
}

Expected<void> Server::not_closed(const std::string& name) const
{
    std::lock_guard lk(dbs_mutex_);
    for (const auto& [oid, s]: sick_) {
        if (!s.closed || s.name != name) continue;
        if (s.damaged()) return sql::sql_error_detail("58030", std::format("database \"{}\" can't be opened: {}", name, s.why), "DROP DATABASE removes it. Another file is looked at when msqld is started again.");
        return sql::sql_error_detail("58030", std::format("database \"{}\" can't be opened after an error of its disk: {}", name, s.why), "msql_health says when it is tried again.");
    }
    return {};
}

// The same of the same database once a minute.
void Server::tell_disk(const std::string& whose, const Error& e)
{
    const std::string state = sql::sqlstate(e), why = sql::sql_detail(e);
    const auto now = Steady::now();
    {
        std::lock_guard lk(dbs_mutex_);
        if (const auto it = told_.find(whose + state); it != told_.end() && now - it->second < std::chrono::minutes(1)) return;
        if (told_.size() > 1000) told_.clear();
        told_[whose + state] = now;
    }
    std::fprintf(stderr, "msqld: database %s: %s (SQLSTATE %s)%s%s\n", whose.c_str(), sql::sql_message(e).c_str(), state.c_str(), why.empty() ? "" : ": ", why.c_str());
}

std::vector<sql::HealthRow> Server::health_rows() const
{
    std::vector<sql::HealthRow> r;
    std::map<std::string, std::string> stopped;
    std::map<uint32_t, sql::Copies::Status::Waits> waits;
    if (group_) waits = group_->copies->status().waits;
    if (group_) for (auto& c: copy_rows()) if (c.state == "stopped") stopped[c.name] = std::move(c.stopped);
    std::lock_guard lk(dbs_mutex_);
    const auto add = [&](uint32_t oid, const std::string& name) {
        sql::HealthRow h{.name = name, .state = "well", .why = {}, .since = {}, .next_try = {}, .healed_at = {}};
        if (const auto it = sick_.find(oid); it != sick_.end()) {
            const Sick& s = it->second;
            h.healed = s.healed;
            if (s.healed) h.healed_at = micros(s.healed_at);
            if (!s.why.empty()) {
                h.state = s.damaged() ? "damaged" : "sick";
                h.why = s.why;
                h.since = micros(s.since);
                h.tries = s.tries;
                if (!s.damaged()) h.next_try = in_time(s.next);
            }
        }
        if (const auto s = stopped.find(name); h.state == "well" && s != stopped.end()) h.state = "stopped", h.why = s->second;
        if (const auto d = damaged_.find(oid); h.state == "well" && d != damaged_.end()) h.state = "damaged", h.why = d->second;
        if (group_ && (h.state == "stopped" || h.state == "damaged")) {
            if (h.state == "stopped" && !placing_.empty()) h.why = placing_;
            if (const auto w = waits.find(oid); w != waits.end()) {
                h.tries = w->second.copies;
                if (!w->second.why.empty()) h.why = h.state == "damaged" ? h.why + "; no copy comes now: " + w->second.why : w->second.why;
                if (w->second.next > Steady::now()) h.next_try = in_time(w->second.next);
            }
        }
        r.push_back(std::move(h));
    };
    if (many()) add(SystemDatabase, {});
    std::map<uint32_t, std::string> all = not_here_;
    for (const auto& [oid, s]: sick_) if (s.closed) all[oid] = s.name;
    for (const auto& [n, h]: dbs_) all[h->oid] = n;
    if (single_) all[single_->oid] = single_->db ? single_->db->name() : options_.db;
    for (const auto& [oid, name]: all) if (oid != SystemDatabase || !many()) add(oid, name);
    return r;
}

}   // namespace memoria::msqld
