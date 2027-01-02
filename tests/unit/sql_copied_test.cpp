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

// A database that has copies on other servers (docs/msqld-copies-design.md, 4 to 7), its storage's
// part: who sees a commit and when, what a lost lead takes back, an open that is in doubt. The
// group is the test itself: it says what is confirmed.

#include "../../dsl-engine/sql/lib/storage/follower.hpp"
#include "../../dsl-engine/sql/lib/session/internal.hpp"

#include <memoria/fibers/fiber.hpp>
#include <memoria/memoria.hpp>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators_all.hpp>

#include <atomic>
#include <csignal>
#include <filesystem>
#include <format>
#include <functional>
#include <optional>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include <sys/resource.h>
#include <unistd.h>

using namespace memoria;
using namespace memoria::sql;
using namespace std::chrono_literals;

namespace {

using Raw = std::vector<uint8_t>;

struct File {
    std::string path;
    File()
    {
        static std::atomic<int> n{0};
        path = (std::filesystem::temp_directory_path() / std::format("copied_{}_{}.mdb", ::getpid(), n++)).string();
        std::filesystem::remove(path);
    }
    File(File&& f): path(std::exchange(f.path, {})) {}
    ~File() { if (!path.empty()) std::filesystem::remove(path); }
    // What a crash now leaves: what is written is there, flushed or not.
    File copy() const
    {
        File f;
        std::filesystem::copy_file(path, f.path);
        return f;
    }
};

template <typename T>
T must(Expected<T> r)
{
    if (!r) FAIL(to_string(r.error()));
    if constexpr (!std::is_void_v<T>) return std::move(*r);
}

Storage& storage(const Database& db) { return *DatabaseAccess::engine(db).st; }
void exec(Database& db, const std::string& text)
{
    INFO(text.substr(0, 300));
    must(db.exec(text));
}
std::string state(const Error& e) { return std::string(sqlstate(e)); }
// "ok", or the error's SQLSTATE.
std::string tried(Database& db, const std::string& text)
{
    auto r = db.exec(text);
    return r ? "ok" : state(r.error());
}
std::string ask(Database& db, const std::string& q)
{
    INFO(q);
    auto s = db.prepare(q);
    if (!s) FAIL(to_string(s.error()));
    std::string out;
    for (;;) {
        if (!must(s->step())) return out;
        if (!out.empty()) out += "; ";
        for (size_t i = 0; i < s->column_count(); i++) out += (i ? "," : "") + format(s->column(i)).value_or("null");
    }
}
// By a session of another thread: it reads the points that were published.
std::string ask_elsewhere(Database& db, const std::string& q)
{
    std::string out;
    std::thread t([&] {
        Database s = db.session();
        auto st = s.prepare(q);
        if (!st) out = state(st.error());
        else if (auto r = st->step(); !r) out = state(r.error());
        else out = *r ? format(st->column(0)).value_or("null") : "none";
        st = std::unexpected(Error{});
        storage(s).release_view();
        storage(s).close_thread_reads_of();
    });
    t.join();
    return out;
}

struct Sent {
    SWMRPlace place;
    Raw bytes;
};

// One server's copy.
struct Server {
    struct Sink final: CommandSink {
        Server& of;
        Raw now;
        explicit Sink(Server& s): of(s) {}
        Expected<void> piece(Storage& from, std::span<const uint8_t> bytes, bool) override
        {
            of.next = from.next_place();
            now.insert(now.end(), bytes.begin(), bytes.end());
            return {};
        }
        void committed() noexcept override
        {
            auto& st = storage(*of.db);
            of.sent.push_back({st.last_place(), std::exchange(now, {})});
            CHECK(of.sent.back().place == of.next);
            if (of.at_once) st.agreed(st.last_place().number);
        }
        void dropped() noexcept override { now.clear(); }
        size_t piece_bytes() const noexcept override { return 700; }
    };

    File file;
    std::optional<Database> db;
    std::optional<Follower> follower;
    std::vector<Sent> sent;         // the committed ones, in this server's lead
    SWMRPlace next;
    bool at_once{true};             // the group confirms each commit as it comes

    explicit Server(File f): file(std::move(f)) { open(); }
    ~Server() { close(); }
    void open() { db.emplace(must(DatabaseAccess::open_copied(file.path))); }
    void close()
    {
        if (!db) return;
        storage(*db).tell(nullptr);
        follower.reset();
        db.reset();
    }
    Storage& st() { return storage(*db); }

    void lead(uint64_t term)
    {
        follower.reset();
        must(st().lead(term));
        st().tell(std::make_unique<Sink>(*this));
    }
    void follow()
    {
        st().tell(nullptr);
        st().follow();
        REQUIRE(st().copy_role() == CopyRole::follows);
        follower.emplace(st());
    }
    void apply(const Sent& t)
    {
        INFO("transaction " << t.place.number << " of term " << t.place.term);
        must(follower->piece(t.bytes, true));
        must(follower->commit(t.place));
        CHECK(st().last_place() == t.place);
    }
    void go_back()
    {
        for (int i = 0; !st().can_go_back() && i < 1000; i++) fibers::this_fiber::sleep_for(1ms);
        must(st().go_back());
    }
};

// A database's file with `setup` in it, and n servers that begin with it.
File made(const std::string& setup)
{
    File f;
    Database db = must(Database::open(f.path, StoreKind::oltp));
    exec(db, "create table t (id int primary key, s text)");
    if (!setup.empty()) exec(db, setup);
    return f;
}
std::unique_ptr<Server> server(const File& f)
{
    auto s = std::make_unique<Server>(f.copy());
    if (s->st().place_before()) must(s->st().settle_doubt(true));
    return s;
}
// As the last commits are.
std::string difference(Server& a, Server& b)
{
    for (Server* s: {&a, &b}) {
        if (s->st().copy_role() == CopyRole::follows) must(s->st().checkpoint());
    }
    return must(Follower::difference(a.st(), b.st()));
}

// A statement of a session of its own, which may wait.
struct Running {
    Database db;
    std::string result;     // tried()'s, when it ended
    fibers::fiber f;
    Running(Database& of, std::string text): db(of.session()), f([this, text = std::move(text)] { result = tried(db, text); }) {}
    ~Running() { if (f.joinable()) f.join(); }
    bool ends(std::chrono::milliseconds most = 5000ms)
    {
        const auto end = std::chrono::steady_clock::now() + most;
        while (result.empty() && std::chrono::steady_clock::now() < end) fibers::this_fiber::sleep_for(1ms);
        return !result.empty();
    }
};
void pass() { fibers::this_fiber::sleep_for(30ms); }

}

TEST_CASE("copied: a COMMIT is seen when the group has it, and returns then", "[sql][copied]")
{
    const File f = made("");
    auto a = server(f), b = server(f);
    CHECK(tried(*a->db, "insert into t values (1, 'nobody leads')") == "25006");
    a->lead(1);
    b->follow();
    a->at_once = false;
    Database other = a->db->session();

    Running one(*a->db, "insert into t values (1, 'one')");
    pass();
    Running two(*a->db, "insert into t values (2, 'two')");
    Running three(*a->db, "insert into t values (3, 'three')");
    pass();
    // All are committed one after another, and none is seen.
    REQUIRE(a->sent.size() == 3);
    CHECK(a->sent[2].place == SWMRPlace{1, 3});
    CHECK((one.result + two.result + three.result) == "");
    CHECK(ask(other, "select count(*) from t") == "0");
    CHECK(ask_elsewhere(*a->db, "select count(*) from t") == "0");

    a->st().agreed(2);
    CHECK(one.ends());
    CHECK(one.result == "ok");
    CHECK(two.ends());
    // The third one waits, and holds up nobody.
    pass();
    CHECK((two.result + three.result) == "ok");
    CHECK(ask(other, "select max(id) from t") == "2");
    CHECK(ask_elsewhere(*a->db, "select max(id) from t") == "2");
    a->st().agreed(3);
    CHECK(three.ends());
    CHECK((two.result + three.result) == "okok");
    CHECK(ask_elsewhere(*a->db, "select max(id) from t") == "3");

    // One that wrote nothing is no transaction of the group's.
    CHECK(tried(*a->db, "delete from t where id > 100") == "ok");
    CHECK(tried(*a->db, "begin; insert into t values (9, 'x'); rollback") == "ok");
    CHECK(a->st().last_place() == SWMRPlace{1, 3});
    for (const Sent& s: a->sent) b->apply(s);
    CHECK(difference(*a, *b) == "");
}

TEST_CASE("copied: a change of the catalog is seen with its point, and nobody writes before", "[sql][copied]")
{
    const File f = made("");
    auto a = server(f), b = server(f);
    a->lead(1);
    b->follow();
    a->at_once = false;
    Database other = a->db->session();

    Running ddl(*a->db, "create table n (a int); insert into n values (7)");
    pass();
    Running write(*a->db, "insert into t values (1, 'after')");
    pass();
    CHECK(a->sent.size() == 1);
    CHECK((ddl.result + write.result) == "");
    CHECK(tried(other, "select * from n") == "42P01");
    CHECK(ask_elsewhere(*a->db, "select count(*) from n") == "42P01");
    CHECK(ask(other, "select count(*) from t") == "0");
    a->at_once = true;
    a->st().agreed(1);
    CHECK((ddl.ends() && write.ends()));
    CHECK((ddl.result + write.result) == "okok");
    CHECK(ask(other, "select a from n") == "7");
    CHECK(ask_elsewhere(*a->db, "select a from n") == "7");
    CHECK(ask_elsewhere(*a->db, "select id from t") == "1");
    for (const Sent& s: a->sent) b->apply(s);
    must(b->st().checkpoint());
    CHECK(ask(*b->db, "select a from n") == "7");
    CHECK(difference(*a, *b) == "");
}

TEST_CASE("copied: a change of the catalog does not come with an earlier commit", "[sql][copied]")
{
    const File f = made("");
    auto a = server(f);
    a->lead(1);
    a->at_once = false;
    Database other = a->db->session();
    Running row(*a->db, "insert into t values (1, 'one')");
    pass();
    Running ddl(*a->db, "alter table t add c int default 5");
    pass();
    REQUIRE(a->sent.size() == 2);
    a->st().agreed(1);
    a->st().agreed(0);      // an old word changes nothing
    CHECK(row.ends());
    pass();
    CHECK(ddl.result == "");
    CHECK(ask(other, "select * from t") == "1,one");
    CHECK(ask_elsewhere(*a->db, "select count(c) from t") == "42703");
    // It can't be cancelled.
    ddl.db.interrupt()->request();
    pass();
    CHECK(ddl.result == "");
    a->st().agreed(2);
    CHECK(ddl.ends());
    CHECK(ddl.result == "ok");
    CHECK(ask(other, "select * from t") == "1,one,5");
    CHECK(ask_elsewhere(*a->db, "select count(c) from t") == "1");
}

TEST_CASE("copied: threads that read see a catalog with its rows", "[sql][copied]")
{
    const File f = made("insert into t select i, 'x' from generate_series(1, 50) i");
    // Its rows are there a while before the catalog.
    struct Hook {
        Hook() { sql::Storage::set_point_shown_hook([] { std::this_thread::sleep_for(std::chrono::milliseconds(2)); }); }
        ~Hook() { sql::Storage::set_point_shown_hook({}); }
    } hook;
    auto a = server(f);
    a->lead(1);
    std::atomic<bool> stop{false};
    std::string wrong[4];
    size_t reads[4]{};
    std::vector<std::thread> threads;
    for (int n = 0; n < 4; n++) {
        threads.emplace_back([&, n] {
            Database s = a->db->session();
            while (!stop && wrong[n].empty()) {
                auto st = s.prepare("select * from t where id = 7");
                if (!st) { wrong[n] = to_string(st.error()); break; }
                auto r = st->step();
                if (!r) wrong[n] = to_string(r.error());
                else if (!*r) wrong[n] = "no row";
                reads[n]++;
            }
            storage(s).release_view();
            storage(s).close_thread_reads_of();
        });
    }
    // Each time the rows go to another container.
    for (int i = 0; i < 50; i++) exec(*a->db, std::format("alter table t alter column s type varchar({})", 10 + i % 2));
    stop = true;
    for (auto& t: threads) t.join();
    for (int n = 0; n < 4; n++) {
        CHECK(wrong[n] == "");
        CHECK(reads[n] > 0);
    }
}

// RL14 (docs/replica-reads-design.md), with a proof that says what the test wants.
TEST_CASE("copied: who leads shows nothing without a proof", "[sql][copied]")
{
    struct Says final: LeadProof {
        std::atomic<uint64_t> term{1}, until{1000};
        mutable std::atomic<uint64_t> time{100}, asked{};
        uint64_t now() const noexcept override { return time; }
        bool holds(uint64_t t, uint64_t at) const noexcept override { asked++; return t == term && at <= until; }
    };
    const File f = made("insert into t values (1, 'one')");
    auto a = server(f);
    const auto proof = std::make_shared<Says>();
    // Who follows needs none.
    a->follow();
    CHECK(ask(*a->db, "select count(*) from t") == "1");
    CHECK(ask_elsewhere(*a->db, "select count(*) from t") == "1");
    CHECK(proof->asked == 0);
    a->follower.reset();
    must(a->st().lead(1, proof));
    a->st().tell(std::make_unique<Server::Sink>(*a));
    CHECK(ask(*a->db, "select count(*) from t") == "1");
    CHECK(proof->asked > 0);
    proof->asked = 0;
    CHECK(ask_elsewhere(*a->db, "select count(*) from t") == "1");
    CHECK(proof->asked > 0);

    // It waits, on this thread and on others.
    const auto elsewhere = [&](std::string& out) { return std::thread([&] { out = ask_elsewhere(*a->db, "select count(*) from t"); }); };
    proof->time = 2000;
    std::string other;
    {
        Running one(*a->db, "select count(*) from t");
        std::thread t = elsewhere(other);
        pass();
        CHECK(one.result == "");
        // A proof that is older than the snapshot does not help.
        proof->until = 1999;
        pass();
        CHECK(one.result == "");
        proof->until = 2000;
        CHECK(one.ends());
        CHECK(one.result == "ok");
        t.join();
        CHECK(other == "1");
    }
    // A transaction's snapshot stays, so it asks once.
    proof->time = 100;
    Database db = a->db->session();
    exec(db, "begin isolation level repeatable read; select * from t");
    proof->time = 3000;
    CHECK(ask(db, "select count(*) from t") == "1");
    exec(db, "commit");
    // It is cancelled.
    {
        Running one(*a->db, "select count(*) from t");
        pass();
        one.db.interrupt()->request();
        CHECK(one.ends());
        CHECK(one.result == "57014");
    }
    // Another term's is none, and the lead is lost: an error once, and then it reads as a follower.
    {
        proof->time = 100;
        proof->term = 2;
        Running one(*a->db, "select count(*) from t"), writes(*a->db, "insert into t values (2, 'two')");
        std::thread t = elsewhere(other);
        pass();
        CHECK(one.result == "");
        CHECK(writes.result == "");
        a->st().tell(nullptr);
        a->st().stop_leading();
        CHECK(one.ends());
        CHECK(one.result == "40001");
        CHECK(writes.ends());
        CHECK(writes.result == "40001");
        t.join();
        CHECK(other == "40001");
        a->go_back();
        a->st().follow();
        CHECK(tried(one.db, "select count(*) from t") == "ok");
        CHECK(ask_elsewhere(*a->db, "select count(*) from t") == "1");
    }
    // It is lost just as a statement fails in a transaction, which goes on without a snapshot till its end. The end is one.
    for (const std::string end: {"rollback", "commit"}) {
        INFO(end);
        proof->time = 100;
        proof->term = a->st().last_place().term + 3;
        must(a->st().lead(proof->term, proof));
        a->st().tell(std::make_unique<Server::Sink>(*a));
        Database one = a->db->session();
        exec(one, "begin");
        exec(one, "insert into t values (3, 'three')");
        proof->time = 3000;
        std::string result;
        fibers::fiber f([&] { result = tried(one, "insert into t values (1, 'again')"); });
        pass();
        CHECK(result == "");
        a->st().tell(nullptr);
        a->st().stop_leading();
        f.join();
        CHECK(result == "23505");
        a->go_back();
        a->st().follow();
        CHECK(one.transaction_status() == 'E');
        CHECK(tried(one, "select 1") == "25P02");
        CHECK(tried(one, end) == "ok");
        CHECK(one.transaction_status() == 'I');
        CHECK(tried(one, "select count(*) from t") == "ok");
        exec(one, "begin");
        CHECK(tried(one, "select count(*) from t") == "ok");
        exec(one, "commit");
    }
}

// Whoever reads "this server leads" beside rows takes them for all that is confirmed.
TEST_CASE("copied: a snapshot of a follower is not one of the leader's, though it leads meanwhile", "[sql][copied]")
{
    struct Says final: LeadProof {
        uint64_t now() const noexcept override { return 1; }
        bool holds(uint64_t, uint64_t) const noexcept override { return true; }
    };
    const File f = made("insert into t values (1, 'one')");
    auto a = server(f);
    a->follow();
    const char* const both = "select pg_is_in_recovery(), count(*) from t";
    const auto row = [](Statement& s) { return *format(s.column(0)) + ", " + *format(s.column(1)); };
    Database block = a->db->session(), one = a->db->session();
    exec(block, "begin isolation level repeatable read; select * from t");
    // A statement that is under way.
    auto s = must(one.prepare("select i, pg_is_in_recovery() from generate_series(1, 2) i, t"));
    REQUIRE(must(s.step()));
    CHECK(row(s) == "1, t");

    a->follower.reset();
    must(a->st().lead(1, std::make_shared<Says>()));
    a->st().tell(std::make_unique<Server::Sink>(*a));
    CHECK(tried(*a->db, "insert into t values (2, 'two')") == "ok");
    REQUIRE(must(s.step()));
    CHECK(row(s) == "2, t");
    s = must(one.prepare(both));
    REQUIRE(must(s.step()));
    CHECK(row(s) == "f, 2");
    {
        auto old = must(block.prepare(both));
        REQUIRE(must(old.step()));
        CHECK(row(old) == "t, 1");
    }
    exec(block, "rollback");
    auto now = must(block.prepare(both));
    REQUIRE(must(now.step()));
    CHECK(row(now) == "f, 2");
}

TEST_CASE("copied: a follower reads", "[sql][copied]")
{
    const File f = made("insert into t values (1, 'one'); create sequence q");
    auto a = server(f), b = server(f);
    a->lead(1);
    b->st().set_leader("server 1 (10.0.0.1:5432)");
    b->follow();
    Database reader = b->db->session();
    for (const char* text: {"insert into t values (5, 'x')", "create table x (a int)", "select nextval('q')", "create temp table y (a int)",
                            "begin; select * from t for update", "select * from t for update", "listen x", "notify x", "select * from changes_of('t')"}) {
        INFO(text);
        auto r = reader.exec(text);
        REQUIRE_FALSE(r);
        CHECK(state(r.error()) == "25006");
        INFO(to_string(r.error()));
        CHECK(to_string(r.error()).find(": this server follows another one") != std::string::npos);
        CHECK(to_string(r.error()).find("The server that leads is server 1 (10.0.0.1:5432)") != std::string::npos);
        exec(reader, "rollback");
    }
    exec(*a->db, "insert into t values (2, 'two')");
    b->apply(a->sent[0]);
    // Rows are seen with the next point, a change of the catalog at once.
    CHECK(ask(reader, "select max(id) from t") == "1");
    exec(*a->db, "alter table t add c int default 3");
    b->apply(a->sent[1]);
    CHECK(ask(*b->db, "select id, c from t order by id") == "1,3; 2,3");
    CHECK(ask_elsewhere(*b->db, "select sum(c) from t") == "6");
    // Rows alone are seen after a point.
    exec(*a->db, "insert into t values (3, 'three')");
    b->apply(a->sent[2]);
    must(b->st().checkpoint());
    CHECK(ask(*b->db, "select max(id) from t") == "3");
    CHECK(ask_elsewhere(*b->db, "select max(id) from t") == "3");
}

TEST_CASE("copied: a lost lead", "[sql][copied]")
{
    const File f = made("insert into t values (1, 'one')");
    auto a = server(f), b = server(f);
    a->lead(1);
    b->follow();
    a->at_once = false;
    const int agreed = GENERATE(0, 1, 2, 3);
    const bool shown_first = GENERATE(false, true);
    INFO(agreed << " agreed, " << (shown_first ? "and shown" : "at the last moment"));

    std::vector<std::unique_ptr<Running>> all;
    for (int i = 0; i < 3; i++) {
        all.push_back(std::make_unique<Running>(*a->db, std::format("insert into t values ({}, 'x')", 10 + i)));
        pass();
    }
    // Somebody has begun on top of them, and somebody else waits to write.
    Database open = a->db->session();
    exec(open, "begin; insert into t values (50, 'open')");
    Running waits(*a->db, "insert into t values (60, 'x')");
    Database reads = a->db->session();
    exec(reads, "begin isolation level repeatable read; select * from t");
    pass();
    if (agreed) a->st().agreed(uint64_t(agreed));
    if (shown_first) pass();
    a->st().stop_leading();
    CHECK(a->st().copy_role() == CopyRole::waits);
    CHECK(waits.ends());
    CHECK(waits.result == "25006");
    CHECK_FALSE(a->st().can_go_back());
    CHECK_FALSE(a->st().go_back());
    CHECK(tried(open, "commit") == "40001");
    a->go_back();
    for (int i = 0; i < 3; i++) {
        INFO("commit " << i + 1);
        CHECK(all[size_t(i)]->ends());
        CHECK(all[size_t(i)]->result == (i < agreed ? "ok" : "40003"));
    }
    CHECK(ask(*a->db, "select count(*) from t") == std::to_string(1 + agreed));
    CHECK(ask_elsewhere(*a->db, "select count(*) from t") == std::to_string(1 + agreed));
    CHECK(ask(reads, "select count(*) from t") == "1");
    exec(reads, "commit");
    CHECK(a->st().last_place() == SWMRPlace{agreed ? 1ull : 0ull, uint64_t(agreed)});

    // The other one has what was confirmed, leads, and its transactions are taken here.
    for (int i = 0; i < agreed; i++) b->apply(a->sent[size_t(i)]);
    must(b->st().checkpoint());
    CHECK(difference(*a, *b) == "");
    b->st().stop_leading();
    b->lead(2);
    a->follow();
    exec(*b->db, "insert into t values (100, 'of b'); alter table t add c int");
    exec(*b->db, "insert into t values (101, 'of b', 1)");
    for (const Sent& s: b->sent) a->apply(s);
    must(a->st().checkpoint());
    CHECK(difference(*a, *b) == "");
    CHECK(b->sent[0].place == SWMRPlace{2, uint64_t(agreed) + 1});
    // And back.
    a->st().stop_leading();
    a->sent.clear();
    a->at_once = true;
    a->lead(3);
    b->st().stop_leading();
    b->go_back();
    b->follow();
    exec(*a->db, "insert into t values (102, 'of a', 2)");
    for (const Sent& s: a->sent) b->apply(s);
    must(b->st().checkpoint());
    CHECK(difference(*a, *b) == "");
}

TEST_CASE("copied: when a server may lead, follow and go back", "[sql][copied]")
{
    const File f = made("create table v (g int, n int); create materialized view s with (incremental = true) as select g, sum(n) as n from v group by g");
    auto a = server(f), b = server(f);
    a->lead(1);
    b->follow();
    CHECK_FALSE(a->st().go_back());
    CHECK_FALSE(a->st().lead(2));
    exec(*a->db, "insert into v values (1, 1000); delete from v");
    a->sent.clear();
    a->at_once = false;
    Running one(*a->db, "insert into v values (1, 10)");
    pass();
    a->st().agreed(3);
    CHECK(one.ends());
    Running two(*a->db, "insert into v values (1, 100)");
    pass();
    // Whoever saw a commit that is taken back is told so, unless it does not want to know.
    Running saw(*a->db, "begin; select * from v for update; commit"), forgets(*a->db, "begin; select * from v for update; rollback"),
        locks(*a->db, "begin; select pg_advisory_xact_lock(7); commit");
    // The same of a transaction that took the writer for nothing.
    Database idle = a->db->session();
    std::string idled;
    fibers::fiber idles([&] {
        must(storage(idle).begin_statement(true));
        auto r = storage(idle).end_statement(true, false);
        idled = r ? "ok" : state(r.error());
    });
    pass();
    CHECK(idled == "");
    CHECK((saw.result + forgets.result + locks.result) == "");
    // A point of what is not confirmed is made for nobody.
    Database saves = a->db->session();
    std::string saved;
    fibers::fiber save([&] { auto r = storage(saves).save(); saved = r ? "ok" : state(r.error()); });
    pass();
    CHECK(saved == "");
    CHECK(ask(*a->db, "select n from s") == "10");
    a->st().stop_leading();
    a->st().follow();
    CHECK(a->st().copy_role() == CopyRole::waits);      // it has a commit that nobody may have
    CHECK_FALSE(a->st().lead(2));
    a->go_back();
    save.join();
    idles.join();
    CHECK(idled == "40003");
    CHECK(saved == "40003");
    CHECK((two.ends() && saw.ends() && forgets.ends() && locks.ends()));
    CHECK(two.result == "40003");
    CHECK(saw.result == "40003");
    CHECK(locks.result == "40003");
    CHECK(forgets.result == "ok");
    CHECK_FALSE(a->st().lead(1));                       // a term has one leader, once
    a->sent.clear();
    a->at_once = true;
    a->lead(2);
    exec(*a->db, "insert into v values (1, 1), (2, 2)");
    CHECK(ask(*a->db, "select g, n from s order by g") == "1,11; 2,2");

    // With nothing to go back over a server follows at once; one that led before may lead again.
    a->st().stop_leading();
    a->follow();
    a->st().stop_leading();
    a->lead(3);
    a->st().stop_leading();
    a->st().tell(nullptr);

    // A follower that leads shows what it has applied.
    b->follower.reset();
    b->follow();
}

TEST_CASE("copied: who leads has shown all that it applied", "[sql][copied]")
{
    const File f = made("");
    auto a = server(f), b = server(f);
    a->lead(1);
    b->follow();
    exec(*a->db, "insert into t values (1, 'one')");
    exec(*a->db, "insert into t values (2, 'two')");
    b->apply(a->sent[0]);
    // One that is dropped waits for nothing.
    must(b->follower->piece({a->sent[1].bytes.data(), a->sent[1].bytes.size() / 2}, false));
    b->follower->drop();
    CHECK(ask(*b->db, "select count(*) from t") == "0");
    b->apply(a->sent[1]);
    CHECK(ask(*b->db, "select count(*) from t") == "0");
    b->st().stop_leading();
    b->lead(2);
    CHECK(ask(*b->db, "select count(*) from t") == "2");
    CHECK(ask_elsewhere(*b->db, "select count(*) from t") == "2");
}

TEST_CASE("copied: a lead lost and had again before a COMMIT looks", "[sql][copied]")
{
    const File f = made("");
    auto a = server(f);
    a->lead(1);
    a->at_once = false;
    size_t early = 0;
    for (uint64_t term = 2; term < 40; term++) {
        INFO("term " << term);
        Running one(*a->db, "insert into t values (1, 'one')");
        fibers::this_fiber::sleep_for(std::chrono::milliseconds(1 + term % 11));
        Running two(*a->db, "insert into t values (2, 'two')");
        fibers::this_fiber::sleep_for(std::chrono::milliseconds(1 + term % 7));
        // The first one looks after the point, and is cancelled. The second one would take its place.
        one.db.interrupt()->request();
        while (!a->st().can_go_back()) fibers::this_fiber::yield();
        a->st().stop_leading();
        must(a->st().go_back());
        // One of them may not have looked yet: the next lead waits for it.
        const bool waits = two.result.empty();
        early += waits;
        a->st().tell(nullptr);
        CHECK(bool(a->st().lead(term)) == !waits);
        CHECK((one.ends() && two.ends()));
        CHECK((one.result + two.result) == "4000340003");
        if (waits) must(a->st().lead(term));
        a->st().tell(std::make_unique<Server::Sink>(*a));
        CHECK(ask(*a->db, "select count(*) from t") == "0");
    }
    CHECK(early > 0);
}

TEST_CASE("copied: the lead is lost under a change of the catalog", "[sql][copied]")
{
    const File f = made("");
    auto a = server(f), b = server(f);
    a->lead(1);
    b->follow();
    a->at_once = false;
    const bool agreed = GENERATE(false, true);
    INFO("agreed: " << agreed);
    Running row(*a->db, "insert into t values (1, 'one')");
    pass();
    Running ddl(*a->db, "alter table t add c int default 5; create temp table mine (x int)");
    pass();
    REQUIRE(a->sent.size() == 2);
    if (agreed) a->st().agreed(2);
    a->st().stop_leading();
    a->go_back();
    CHECK((row.ends() && ddl.ends()));
    CHECK(row.result == (agreed ? "ok" : "40003"));
    CHECK(ddl.result == (agreed ? "25006" : "40003"));     // the second statement could not write any more
    CHECK(tried(*a->db, "select c from t") == (agreed ? "ok" : "42703"));
    CHECK(tried(ddl.db, "select c from t") == (agreed ? "ok" : "42703"));
    CHECK(ask_elsewhere(*a->db, "select count(c) from t") == (agreed ? "1" : "42703"));
    if (agreed) for (const Sent& s: a->sent) b->apply(s);
    CHECK(difference(*a, *b) == "");
}

// While it is there, no file can be written past `bytes`.
struct Limit {
    rlimit old{};
    void (*handler)(int){};
    explicit Limit(rlim_t bytes)
    {
        REQUIRE(::getrlimit(RLIMIT_FSIZE, &old) == 0);
        handler = std::signal(SIGXFSZ, SIG_IGN);
        rlimit now = old;
        now.rlim_cur = bytes;
        REQUIRE(::setrlimit(RLIMIT_FSIZE, &now) == 0);
    }
    ~Limit() { ::setrlimit(RLIMIT_FSIZE, &old), std::signal(SIGXFSZ, handler); }
};

// The database's commit goes first (docs/session-store-design.md, SS-2). Here the session's store has more to write than a file may have.
TEST_CASE("copied: the session's store fails after the database's commit", "[sql][copied]")
{
    const File f = made("insert into t values (1, 'one')");
    auto a = server(f), b = server(f);
    a->lead(1);
    b->follow();
    a->at_once = false;
    const bool agreed = GENERATE(true, false);
    INFO("agreed: " << agreed);
    Database s = a->db->session();
    exec(s, "create temp table before (x int); insert into before values (7)");
    const size_t first = a->sent.size();
    exec(s, "begin; alter table t add c int default 5; create temp table mine as select x, repeat(md5(x::text), 4) as m from generate_series(1, 100000) x");

    std::string result;
    {
        const Limit limit(6u << 20);
        fibers::fiber commit([&] { result = tried(s, "commit"); });
        pass();
        REQUIRE(a->sent.size() == first + 1);
        CHECK(result == "");                    // it waits, whatever became of the other store
        CHECK(tried(*a->db, "select c from t") == "42703");
        if (agreed) a->st().agreed(a->st().last_place().number);
        else {
            a->st().stop_leading();
            a->go_back();
        }
        commit.join();
    }
    CHECK(result == (agreed ? "58030" : "40003"));
    // What the group has is there, for all; of the session's own what was there before.
    for (Database* d: {&*a->db, &s}) CHECK(tried(*d, "select c from t") == (agreed ? "ok" : "42703"));
    CHECK(ask_elsewhere(*a->db, "select count(*) from t") == "1");
    CHECK(tried(s, "select * from mine") == "42P01");
    CHECK(ask(s, "select x from before") == "7");
    if (!agreed) return;
    b->apply(a->sent.back());
    CHECK(difference(*a, *b) == "");
    // And it goes on.
    a->at_once = true;
    exec(*a->db, "insert into t values (2, 'two', 6)");
    b->apply(a->sent.back());
    CHECK(tried(s, "create temp table mine (x int)") == "ok");
    CHECK(difference(*a, *b) == "");
}

TEST_CASE("copied: a COMMIT's wait is cancelled", "[sql][copied]")
{
    const File f = made("");
    auto a = server(f);
    a->lead(1);
    a->at_once = false;
    Running one(*a->db, "insert into t values (1, 'one')");
    pass();
    one.db.interrupt()->request();
    CHECK(one.ends());
    CHECK(one.result == "40003");
    CHECK(ask(*a->db, "select count(*) from t") == "0");
    SECTION("of two that wait") {
        Running two(*a->db, "insert into t values (2, 'two')");
        pass();
        Running three(*a->db, "insert into t values (3, 'three')");
        pass();
        REQUIRE(a->sent.size() == 3);
        three.db.interrupt()->request();
        CHECK(three.ends());
        CHECK(three.result == "40003");
        CHECK(two.result == "");
        a->st().agreed(3);
        CHECK(two.ends());
        CHECK(two.result == "ok");
        must(a->st().show_agreed());
        CHECK(ask(*a->db, "select count(*) from t") == "3");
    }
    SECTION("nobody waits, and it is shown") {
        a->st().agreed(1);
        CHECK(ask(*a->db, "select count(*) from t") == "0");
        must(a->st().show_agreed());
        CHECK(ask(*a->db, "select count(*) from t") == "1");
        CHECK(ask_elsewhere(*a->db, "select count(*) from t") == "1");
    }
    SECTION("the next one shows both") {
        Running two(*a->db, "insert into t values (2, 'two')");
        pass();
        CHECK(two.result == "");
        a->st().agreed(2);
        CHECK(two.ends());
        CHECK(two.result == "ok");
        CHECK(ask(*a->db, "select count(*) from t") == "2");
    }
    SECTION("it is taken back") {
        a->st().stop_leading();
        a->go_back();
        CHECK(ask(*a->db, "select count(*) from t") == "0");
    }
}

TEST_CASE("copied: an open in doubt", "[sql][copied]")
{
    const File f = made("insert into t values (1, 'one')");
    auto a = server(f), b = server(f);
    a->lead(1);
    b->follow();
    exec(*a->db, "insert into t values (2, 'two')");
    CHECK(must(a->st().make_point()));
    a->at_once = false;
    const bool ddl = GENERATE(false, true);
    const bool confirmed = GENERATE(false, true);
    INFO("a catalog: " << ddl << ", confirmed: " << confirmed);
    Running last(*a->db, ddl ? "begin; create table n as select * from t; alter table t add c int default 7; commit" : "insert into t values (3, 'three')");
    pass();
    CHECK(must(a->st().make_point()));
    CHECK(a->st().on_disk_place() == SWMRPlace{1, 1});
    // Its point is on the disk, and the group has not answered.
    {
        Server c(a->file.copy());
        CHECK(c.st().last_place() == SWMRPlace{1, 2});
        CHECK((c.st().place_before() == SWMRPlace{1, 1}));
        CHECK_FALSE(c.st().lead(2));
        CHECK(tried(*c.db, "insert into t values (9, 'x')") == "25006");
        c.st().follow();
        CHECK(c.st().copy_role() == CopyRole::waits);
        CHECK_FALSE(c.st().go_back());
        // Its sessions have read what may be taken back.
        std::optional<Database> other(c.db->session());
        const std::string made = "select count(*) from n";
        for (Database* d: {&*c.db, &*other}) CHECK(tried(*d, made) == (ddl ? "ok" : "42P01"));
        const std::string rows = "select * from t where id = 1";
        for (Database* d: {&*c.db, &*other}) CHECK(ask(*d, rows) == (ddl ? "1,one,7" : "1,one"));
        exec(*c.db, "begin; select * from t");
        CHECK_FALSE(c.st().settle_doubt(false));
        CHECK(ask(*other, rows) == (ddl ? "1,one,7" : "1,one"));
        exec(*c.db, "commit");
        must(c.st().settle_doubt(confirmed));
        for (Database* d: {&*c.db, &*other}) CHECK(tried(*d, made) == (confirmed && ddl ? "ok" : "42P01"));
        for (Database* d: {&*c.db, &*other}) CHECK(ask(*d, rows) == (confirmed && ddl ? "1,one,7" : "1,one"));
        other.reset();
        CHECK(ask_elsewhere(*c.db, made) == (confirmed && ddl ? "2" : "42P01"));
        CHECK_FALSE(c.st().place_before().has_value());
        CHECK_FALSE(c.st().settle_doubt(confirmed));
        CHECK(c.st().last_place() == SWMRPlace{1, confirmed ? 2ull : 1ull});
        CHECK(ask(*c.db, "select count(*) from t") == (confirmed && !ddl ? "3" : "2"));
        CHECK(tried(*c.db, "select * from n") == (confirmed && ddl ? "ok" : "42P01"));
        b->apply(a->sent[0]);
        if (confirmed) b->apply(a->sent[1]);
        CHECK(difference(c, *b) == "");
        // It writes, and what it writes is there after the next open.
        c.lead(2);
        exec(*c.db, "insert into t (id, s) values (20, 'new'); create table m (a int)");
        REQUIRE(c.sent.size() == 2);
        for (const Sent& s: c.sent) b->apply(s);
        CHECK(difference(c, *b) == "");
        c.close();
        c.open();
        must(c.st().settle_doubt(true));
        CHECK(c.st().last_place() == c.sent.back().place);
        CHECK(difference(c, *b) == "");
    }
    a->st().agreed(2);
    CHECK(last.ends());
    CHECK(a->st().on_disk_place() == SWMRPlace{1, 2});
}

namespace {
// What is surely confirmed in the file that a crash leaves now. The file doubts its last commit, and the group knows how far it was: what it
// was told of is confirmed.
SWMRPlace after_a_crash(Server& s)
{
    Server c(s.file.copy());
    const SWMRPlace last = c.st().last_place();
    return last == s.st().on_disk_place() ? last : c.st().place_before().value_or(last);
}
}

// docs/shown-commits-design.md
TEST_CASE("copied: what is shown is on the disk later", "[sql][copied][shown]")
{
    const File f = made("");
    auto a = server(f), b = server(f);
    const SWMRPlace none{};
    a->lead(1);
    b->follow();
    exec(*a->db, "insert into t values (1, 'one')");
    exec(*a->db, "create table n as select 7 as x");
    // A COMMIT makes no point, nor does a change of the catalog, on either server.
    for (const Sent& s: a->sent) b->apply(s);
    must(b->st().show_applied());
    for (Server* s: {&*a, &*b}) {
        CHECK(s->st().shown_place() == SWMRPlace{1, 2});
        CHECK(ask_elsewhere(*s->db, "select x from n") == "7");
        CHECK(ask_elsewhere(*s->db, "select id from t") == "1");
        CHECK(s->st().on_disk_place() == none);
        CHECK(after_a_crash(*s) == none);
        CHECK(s->st().point_lags());
        CHECK(s->st().bytes_since_point() > 0);
        CHECK(must(s->st().make_point()));
        CHECK(s->st().on_disk_place() == SWMRPlace{1, 2});
        CHECK(after_a_crash(*s) == SWMRPlace{1, 2});
        CHECK_FALSE(s->st().point_lags());
        CHECK_FALSE(must(s->st().make_point()));
    }
    // A point has commits that nobody has confirmed: it counts when they are, and no other is made before.
    a->at_once = false;
    Running third(*a->db, "insert into t values (3, 'three')");
    pass();
    CHECK(must(a->st().make_point()));
    CHECK(a->st().on_disk_place() == SWMRPlace{1, 2});
    Running fourth(*a->db, "insert into t values (4, 'four')");
    pass();
    CHECK_FALSE(must(a->st().make_point()));
    CHECK(a->st().point_lags());
    CHECK(after_a_crash(*a) == SWMRPlace{1, 2});
    a->st().agreed(3);
    CHECK(third.ends());
    CHECK(a->st().on_disk_place() == SWMRPlace{1, 3});
    // CHECKPOINT waits for its own commits, and makes a point that counts.
    Running checkpoint(*a->db, "checkpoint");
    pass();
    CHECK(checkpoint.result == "");
    a->st().agreed(4);
    CHECK(checkpoint.ends());
    CHECK(checkpoint.result == "ok");
    CHECK(fourth.ends());
    CHECK(a->st().on_disk_place() == SWMRPlace{1, 4});
    CHECK(after_a_crash(*a) == SWMRPlace{1, 4});

    // The lead is lost, with a point of what is taken back.
    Running fifth(*a->db, "insert into t values (5, 'five')");
    pass();
    CHECK(must(a->st().make_point()));
    a->st().stop_leading();
    CHECK_FALSE(must(a->st().make_point()));
    a->go_back();
    CHECK(fifth.ends());
    CHECK(fifth.result == "40003");
    CHECK(a->st().on_disk_place() == SWMRPlace{1, 4});
    CHECK(after_a_crash(*a) == SWMRPlace{1, 4});
    CHECK(ask_elsewhere(*a->db, "select max(id) from t") == "4");
}

TEST_CASE("copied: the lead is lost while a point is made", "[sql][copied][shown]")
{
    auto a = server(made(""));
    a->lead(1);
    for (uint64_t n = 1; n <= 20; n++) {
        exec(*a->db, std::format("insert into t values ({}, 's')", n));
        a->at_once = false;
        Running lost(*a->db, std::format("insert into t select {} + i, repeat('x', 500) from generate_series(1, 300) i", n * 1000));
        pass();
        const SWMRPlace last = a->st().shown_place();
        bool begun = false;
        fibers::fiber f([&] {
            begun = true;
            must(a->st().make_point());
        });
        while (!begun) fibers::this_fiber::yield();
        a->st().stop_leading();
        a->go_back();
        f.join();
        CHECK(lost.ends());
        CHECK(lost.result == "40003");
        CHECK(a->st().shown_place() == last);
        // The point is gone with what it had, and the next one is not held up by it.
        CHECK(a->st().on_disk_place() <= last);
        if (n % 2) {
            must(a->st().make_point());
            CHECK(a->st().on_disk_place() == last);
            CHECK(after_a_crash(*a) == last);
        }
        CHECK(ask(*a->db, "select count(*) from t") == std::to_string(n));
        a->st().tell(nullptr);
        a->sent.clear();
        a->lead(n + 1);
        a->at_once = true;
    }
}

// One of the COMMITs that wait shows what is confirmed, maybe not its own. 40003 for both: 58030 is told of a transaction that is not there.
TEST_CASE("copied: what is confirmed can't be written", "[sql][copied][shown]")
{
    auto a = server(made(""));
    a->lead(1);
    a->at_once = false;
    Database one = a->db->session(), two = a->db->session();
    std::string first, second;
    const auto writes = [](Database& db, const char* text, std::string& said) {
        return fibers::fiber([&db, text, &said] {
            auto r = db.exec(text);
            said = r ? "ok" : state(r.error()) + " " + to_string(r.error());
        });
    };
    fibers::fiber f = writes(one, "insert into t values (1, 'one')", first), g = writes(two, "insert into t values (2, 'two')", second);
    pass();
    REQUIRE(a->sent.size() == 2);
    {
        const Limit limit(4096);
        a->st().agreed(1);
        f.join();
        g.join();
    }
    INFO(first << "\n" << second);
    CHECK(first.starts_with("40003"));
    CHECK(first.contains("the transaction is committed, but this server can't write"));
    CHECK(second.starts_with("40003"));
    CHECK(second.contains("it is not known whether the transaction was committed"));
}

TEST_CASE("copied: a point is confirmed as the lead is lost", "[sql][copied][shown]")
{
    auto a = server(made(""));
    a->lead(1);
    a->at_once = false;
    Running one(*a->db, "insert into t values (1, 'one')");
    pass();
    CHECK(must(a->st().make_point()));
    Running two(*a->db, "insert into t values (2, 'two')");
    pass();
    CHECK(a->st().on_disk_place() == SWMRPlace{});
    // Nobody has shown it when the lead goes.
    a->st().agreed(1);
    a->st().stop_leading();
    a->go_back();
    CHECK(one.ends());
    CHECK(two.ends());
    CHECK(one.result == "ok");
    CHECK(two.result == "40003");
    CHECK(a->st().shown_place() == SWMRPlace{1, 1});
    CHECK(a->st().on_disk_place() == SWMRPlace{1, 1});
    CHECK(after_a_crash(*a) == SWMRPlace{1, 1});
}

TEST_CASE("copied: a server that led has the tables that its other sessions made", "[sql][copied]")
{
    const File f = made("");
    auto a = server(f), b = server(f);
    a->lead(1);
    b->follow();
    {
        Database other = a->db->session();
        exec(other, "create table u (a int)");
    }
    b->apply(a->sent.back());
    b->lead(2);
    exec(*b->db, "insert into u values (7)");
    // Nothing is left to be written: the store's last commit is on the disk.
    must(a->st().checkpoint());
    a->st().stop_leading();
    a->go_back();
    a->follow();
    a->apply(b->sent.back());
    CHECK(difference(*b, *a) == "");        // and what was applied is shown
    CHECK(ask(*a->db, "select a from u") == "7");
}

TEST_CASE("copied: changes_of tells what is confirmed", "[sql][copied]")
{
    const File f = made("");
    auto a = server(f);
    a->lead(1);
    struct Listener {
        Database db;
        std::vector<std::string> told;
        std::string end;
        fibers::fiber f;
        explicit Listener(Server& s): db(s.db->session())
        {
            f = fibers::fiber([this] {
                auto st = must(db.prepare("select id from changes_of('t')"));
                for (;;) {
                    auto r = st.step();
                    if (!r) end = state(r.error());
                    if (!r || !*r) break;
                    told.push_back(format(st.column(0)).value_or("null"));
                }
            });
        }
        ~Listener()
        {
            if (end.empty()) db.interrupt()->request();
            (void)f.join();
        }
    };
    // It ends with the lead: another server's sessions write from now on.
    std::optional<Listener> ear(std::in_place, *a);
    auto& told = ear->told;
    pass();
    a->at_once = false;
    Running one(*a->db, "insert into t values (1, 'one')");
    pass();
    Running two(*a->db, "insert into t values (2, 'two')");
    pass();
    CHECK(told.size() == 0);
    a->st().agreed(1);
    CHECK(one.ends());
    pass();
    CHECK(told == std::vector<std::string>{"1"});
    a->st().stop_leading();
    a->go_back();
    CHECK(two.ends());
    pass();
    CHECK(ear->end == "25006");
    CHECK(told == std::vector<std::string>{"1"});
    a->lead(2);
    ear.emplace(*a);
    pass();
    // Two commits in one point, and only the first of them is confirmed: shown when the server goes back.
    Running three(*a->db, "insert into t values (3, 'three')"), four(*a->db, "insert into t values (4, 'four')");
    pass();
    a->st().agreed(2);
    a->st().stop_leading();
    a->go_back();
    CHECK((three.ends() && four.ends()));
    CHECK((three.result + four.result) == "ok40003");
    pass();
    CHECK(ear->end == "25006");
    // It begins with the rows that are there, and does not wait for the end of a point that has more.
    CHECK((ear->told == std::vector<std::string>{"1"} || ear->told == std::vector<std::string>{"1", "3"}));
    a->lead(3);
    a->at_once = true;
    ear.emplace(*a);
    pass();
    exec(*a->db, "insert into t values (5, 'five')");
    pass();
    CHECK(ear->told == std::vector<std::string>{"1", "3", "5"});
    ear.reset();
}

TEST_CASE("copied: what cannot have copies", "[sql][copied]")
{
    File none;
    CHECK_FALSE(DatabaseAccess::open_copied(none.path));
    CHECK_FALSE(std::filesystem::exists(none.path));
    File f;
    { Database db = must(Database::open(f.path, StoreKind::swmr)); }
    CHECK_FALSE(DatabaseAccess::open_copied(f.path));
}

// MC2 to MC4: any order of commits, confirmations and lost leads. Every COMMIT that returned is there, one that
// got 40003 is there everywhere or nowhere, and the servers do not differ.
// CD1 to CD3 (docs/copies-compared-design.md).
TEST_CASE("copied: what copies add up to after one and the same transaction", "[sql][copied][compared]")
{
    const File f = made("create table big (id int primary key, s text); insert into big select i, repeat(md5(i::text), 1 + i % 400) from generate_series(1, 300) i; "
                        "create index on t (s); create sequence q; create view v as select * from t");
    auto a = server(f), b = server(f);
    a->lead(1);
    b->follow();
    size_t applied = 0;
    const auto all_of = [&] { while (applied < a->sent.size()) b->apply(a->sent[applied++]); };
    int asks[2]{};
    a->st().on_compare([&] { asks[0]++; });
    b->st().on_compare([&] { asks[1]++; });
    const auto sums = [](Server& s, const std::function<bool ()>& pause = [] { return true; }) {
        Database own = s.db->session();
        return must(storage(own).sums(pause));
    };
    CHECK_FALSE(sums(*a));
    CHECK(must(a->st().compared_at()) == 0);
    exec(*a->db, "insert into t select i, 'row ' || i from generate_series(1, 1000) i; select nextval('q')");

    Database on_a = a->db->session();
    const uint64_t n = must(storage(on_a).compare_copies(1000));
    CHECK(n == a->st().last_place().number);
    CHECK(asks[0] == 1);
    // Nobody waits for the sums, and they are of what was.
    exec(*a->db, "update t set s = 'later' where id % 3 = 0; create table late (x int); drop table big");
    all_of();
    must(b->st().show_applied());
    CHECK(asks[1] == 1);
    const auto x = sums(*a), y = sums(*b);
    REQUIRE((x && y));
    CHECK(x->place == y->place);
    CHECK(x->place.number == n);
    CHECK(x->at == 1000);
    CHECK(x->all == y->all);
    CHECK(x->total() == y->total());
    CHECK(x->bytes > 1'000'000);
    CHECK_FALSE(sums(*a));                      // once
    CHECK(must(b->st().compared_at()) == 1000);
    CHECK(ask(*a->db, "select count(*) from t where s = 'later'") == "333");
    CHECK(difference(*a, *b) == "");

    // Given up in the middle, and while others write in the pauses.
    must(storage(on_a).compare_copies(500));    // a clock that went back
    CHECK(must(a->st().compared_at()) == 1001);
    int pauses = 0;
    CHECK_FALSE(sums(*a, [&] { return ++pauses < 3; }));
    CHECK(pauses == 3);
    exec(*a->db, "insert into t select i, repeat('x', 500) from generate_series(2000, 4000) i");
    must(storage(on_a).compare_copies(2000));
    int at = 5000;
    const auto u = sums(*a, [&] { exec(*a->db, std::format("insert into t values ({}, 'x'); delete from t where id = {}", at, at - 3000)); at++; return true; });
    CHECK(at > 5010);
    all_of();
    must(b->st().show_applied());
    const auto v = sums(*b);
    REQUIRE((u && v));
    CHECK(u->place == v->place);
    CHECK(u->all == v->all);
    CHECK(u->all != x->all);
    CHECK(difference(*a, *b) == "");

    // One row that differs, in a file that somebody else wrote in: its table, and the index.
    must(b->st().checkpoint());
    b->close();
    {
        Database alone = must(Database::open(b->file.path, StoreKind::oltp));
        exec(alone, "update t set s = 'Row 1' where id = 1");
    }
    b->open();
    if (b->st().place_before()) must(b->st().settle_doubt(true));
    REQUIRE(b->st().last_place() == a->st().last_place());
    b->follow();
    b->st().on_compare([&] { asks[1]++; });
    a->st().on_compare({});
    must(storage(on_a).compare_copies(3000));
    all_of();
    const auto w = sums(*a), z = sums(*b);
    REQUIRE((w && z));
    CHECK(w->total() != z->total());
    std::string in;
    for (const auto& [c, sum]: w->all) if (!z->all.contains(c) || z->all.at(c) != sum) in += must(a->st().container_of(c)) + "; ";
    CHECK(in == "the table \"t\"; the index \"t_s_idx\"; ");
    CHECK(must(a->st().container_of(3)) == "the catalog");

    CHECK(tried(on_a, "begin") == "ok");
    CHECK(state(storage(on_a).compare_copies(1).error()) == "25001");
    exec(on_a, "rollback");
    CHECK(state(b->st().compare_copies(1).error()) == "25006");
}

TEST_CASE("copied: a random schedule", "[sql][copied]")
{
    const unsigned seed = GENERATE(range(1u, 13u));
    INFO("seed " << seed);
    std::mt19937 rng(seed);
    const auto chance = [&](unsigned n) { return rng() % n == 0; };
    const File f = made("create index on t (s); create sequence q");
    std::vector<std::unique_ptr<Server>> all;
    for (int i = 0; i < 2; i++) all.push_back(server(f));
    size_t lead = 0;
    all[0]->lead(1);
    all[1]->follow();
    all[0]->at_once = false;
    struct One {
        int id;
        std::unique_ptr<Running> run;
        bool later{};       // it may be confirmed after its COMMIT failed: never here
    };
    std::vector<One> under;
    std::set<int> there, gone;
    int id = 0, tables = 0;
    size_t applied = 0;
    uint64_t term = 1, agreed = 0, first = 0;   // first: the number that the lead began with

    const auto finish = [&] {
        for (One& o: under) {
            REQUIRE(o.run->ends());
            INFO("transaction of " << o.id << ": " << o.run->result);
            if (o.run->result == "ok") there.insert(o.id);
            else if (o.run->result == "40003" || o.run->result == "25006" || o.run->result == "40001") gone.insert(o.id);
            else FAIL("another error");
        }
        under.clear();
    };
    const auto compare = [&](Server& l, Server& o) {
        CHECK(difference(l, o) == "");
        std::string ids;
        for (int i: there) ids += (ids.empty() ? "" : "; ") + std::to_string(i);
        CHECK(ask(*l.db, "select id from t order by id") == ids);
    };
    for (int step = 0; step < 60; step++) {
        Server& l = *all[lead];
        Server& o = *all[1 - lead];
        if (chance(4)) {
            // SC4: what is said to be on the disk is there after a crash, and no more is taken for confirmed than was.
            Server& s = *all[rng() % 2];
            if (chance(2)) must(s.st().make_point());
            const SWMRPlace said = s.st().on_disk_place();
            const SWMRPlace sure = after_a_crash(s);
            CHECK(sure >= said);
            CHECK(sure.number <= agreed);
        }
        switch (rng() % 8) {
            case 0: case 1: case 2: case 3: {
                const int n = ++id;
                std::string text = std::format("insert into t values ({}, 's' || nextval('q'))", n);
                if (chance(6)) text = std::format("begin; create table n{} (a int); {}; commit", ++tables, text);
                else if (chance(5)) text = std::format("begin; {}; insert into t select -g, repeat('x', 200) from generate_series(1, 40) g; delete from t where id < 0; commit", text);
                under.push_back({n, std::make_unique<Running>(*l.db, text)});
                if (chance(2)) fibers::this_fiber::sleep_for(std::chrono::milliseconds(rng() % 8));
                break;
            }
            case 4: case 5: {
                // Some more of what was sent is confirmed.
                if (l.sent.empty()) break;
                const uint64_t last = l.sent.back().place.number;
                if (last > agreed) agreed += 1 + rng() % (last - agreed);
                l.st().agreed(agreed);
                for (; applied < l.sent.size() && l.sent[applied].place.number <= agreed; applied++) o.apply(l.sent[applied]);
                break;
            }
            case 6: must(l.st().show_agreed()); break;
            case 7: {
                if (!chance(3)) break;
                l.st().stop_leading();
                l.go_back();
                finish();
                for (; applied < l.sent.size() && l.sent[applied].place.number <= agreed; applied++) o.apply(l.sent[applied]);
                compare(l, o);
                // The other one, or the same again.
                l.st().tell(nullptr);
                if (chance(2)) {
                    lead = 1 - lead;
                    l.follow();
                    all[lead]->st().stop_leading();
                }
                term++;
                all[lead]->sent.clear();
                applied = 0;
                first = all[lead]->st().last_place().number;
                agreed = first;
                all[lead]->lead(term);
                all[lead]->at_once = false;
                break;
            }
        }
    }
    Server& l = *all[lead];
    l.at_once = true;
    if (!l.sent.empty()) l.st().agreed(l.sent.back().place.number);
    finish();
    for (; applied < l.sent.size(); applied++) all[1 - lead]->apply(l.sent[applied]);
    must(l.st().show_agreed());
    compare(l, *all[1 - lead]);
}
