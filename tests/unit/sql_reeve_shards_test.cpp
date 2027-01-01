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

// Actors of Reeve in shards, as msqld has them (docs/reeve-actors-design.md, 8), without msqld:
// the sessions are this thread's, and it runs the actions itself.

#include <memoria/sql/actors.hpp>
#include <memoria/sql/database.hpp>
#include <memoria/sql/datalog.hpp>
#include <memoria/sql/errors.hpp>
#include <memoria/sql/value.hpp>

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <string>
#include <thread>

#include <unistd.h>

using namespace memoria;
using namespace memoria::sql;
using Catch::Matchers::ContainsSubstring;
namespace fs = std::filesystem;

namespace {

constexpr int64_t Start = 1'798'000'000'000;       // in December 2026

// A database whose actors are in a directory.
struct Place {
    fs::path path;
    std::atomic<int64_t> clock{Start};
    std::shared_ptr<ActorHost> host;
    std::optional<Database> db;
    uint64_t longest{1000};
    bool away{};                       // the sessions hear of no actors
    std::chrono::milliseconds step_limit{10'000};

    explicit Place(std::string_view name): path(fs::temp_directory_path() / std::format("memoria-reeve-{}-{}", name, ::getpid()))
    {
        fs::remove_all(path);
        auto made = Database::open();
        REQUIRE(made);
        db.emplace(std::move(*made));
        Database::ServerHooks hooks;
        hooks.actors = [this](bool make) -> Expected<std::shared_ptr<ActorHost>> {
            if (away) return nullptr;
            if (!host && (make || ActorHost::there(path.string()))) {
                ActorHost::Settings s;
                s.shards = 3;
                s.pin = false;
                s.clock = [this] { return clock.load(); };
                s.longest = longest;
                s.step_limit = step_limit;
                LOGOS_TRY(host, ActorHost::open(path.string(), s));
                auto session = db->session();
                LOGOS_TRY_VOID(host->resume(session));
            }
            return host;
        };
        db->set_server_hooks(std::move(hooks));
    }
    ~Place()
    {
        close();
        std::error_code ec;
        fs::remove_all(path, ec);
    }
    void close()
    {
        if (host) CHECK(host->stop());
        host.reset();
    }

    // As a kill does: what no turn has written is lost, and so is what was in memory.
    void crash() { host.reset(); }

    void exec(std::string_view text) { exec(*db, text); }
    static void exec(Database& db, std::string_view text)
    {
        auto r = db.exec(text);
        if (!r) FAIL(std::string(text) + ": " + sql_message(r.error()) + "\n" + sql_detail(r.error()) + "\n" + sql_hint(r.error()) + "\n" + sql_context(r.error()));
    }
    std::string rows(std::string_view sql) { return rows(*db, sql); }
    static std::string rows(Database& db, std::string_view sql)
    {
        std::string out;
        auto st = db.prepare(sql);
        if (!st) return "error: " + sql_message(st.error());
        while (true) {
            auto r = st->step();
            if (!r) return "error: " + sql_message(r.error());
            if (!*r) break;
            std::string line;
            for (size_t i = 0; i < st->column_count(); i++) {
                auto t = format(st->column(i));
                line += (i ? "|" : "") + (t ? std::string(*t) : std::string("null"));
            }
            out += (out.empty() ? "" : "\n") + line;
        }
        return out;
    }
    std::string error(std::string_view sql)
    {
        auto r = db->exec(sql);
        return r ? std::string("none") : sql_message(r.error());
    }
    void module(std::string_view text) { exec("create or replace module as $reeve$" + std::string(text) + "$reeve$"); }

    // Till nobody has anything to do; how many tries of actions were run.
    int settle()
    {
        int n = 0;
        for (;;) {
            host->rest();
            if (!host->waiting()) return n;
            auto a = host->next();
            REQUIRE(a);
            auto session = db->session();
            host->run(session, a);
            n++;
        }
    }
    // A time comes, and the shards see it.
    int pass(int64_t ms)
    {
        clock += ms;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        return settle();
    }
    std::string lost()
    {
        std::string r;
        auto all = host->refused();
        REQUIRE(all);
        for (const auto& x: *all) r += (r.empty() ? "" : "\n") + x.event + ": " + x.why;
        return r;
    }
};

constexpr std::string_view Clerk = R"(module m;
pub schema Paid { left: int, sum: numeric }
pub actor clerk {
    pub event placed(id: int, amount: numeric, who: text);
    pub event paid(id: int);
    pub event wrong();
    event mailed(id: int);
    pub state open(id: int, amount: numeric, who: text);
    pub state sent(id: int);
    state name(s: text);
    timer remind(at: timestamptz, id: int);
    on new(name: text) {
        if name == "" { reject("a clerk has a name"); }
        sql insert into name values ($name);
    }
    on placed(id, amount, who) {
        if amount <= 0 { reject("the amount must be positive"); }
        sql insert into open values ($id, $amount, $who);
        sql insert into remind values (now() + interval '3 days', $id);
        reply(@{count: ${value(sql select count(*) from open)}});
    }
    on paid(id) {
        sql delete from open where id = $id;
        sql delete from remind where id = $id;
    }
    on remind(at, id) { do mail(id); }
    on mailed(id) { sql insert into sent values ($id); }
    on wrong() { sql insert into sent values (1 / 0); }
    do mail(id: int) retry 2 {
        sql insert into letters values ($id, ${self as text});
        send self.mailed(id);
    }
    pub fn debt() -> numeric { return coalesce(value(sql select sum(amount) from open), 0); }
    pub fn called() -> text { return value(sql select s from name); }
}
pub task place(c: actor, id: int, amount: numeric) { return call c.placed(id, amount, "task"); }
pub task made(name: text) -> actor {
    let c = clerk.new(name);
    send c.placed(1, 5, "made");
    let r = call c.placed(2, 6, "made");
    sql insert into log values (${r.count as text});
    return c;
}
pub fn three(c: actor) {
    send c.placed(10, 1, "both");
    try { send c.placed(11, 1, "both"); fail("no", "undone"); } catch e {}
    send c.placed(12, 1, "both");
}
)";

}

TEST_CASE("reeve shards: an actor from SQL", "[reeve]")
{
    Place p("sql");
    p.exec("create table letters (id int, clerk text); create table log (t text)");
    p.module(Clerk);
    CHECK(p.rows("select count(*) from m.clerk_open") == "0");       // no actors and no directory
    CHECK_FALSE(fs::exists(p.path));

    const std::string c = p.rows("select m.clerk_new('Ann')");
    REQUIRE(c.size() == 36);
    CHECK(p.rows("select m.clerk_called('" + c + "')") == "Ann");
    p.exec("select m.clerk_placed('" + c + "', 1, 10.50, 'x')");
    p.exec("insert into m.clerk_placed (actor, id, amount, who) values ('" + c + "', 2, 20, 'y'), ('" + c + "', 3, 30, 'z')");
    CHECK(p.rows("select id, amount, who from m.clerk_open where actor = '" + c + "' order by id") == "1|10.5|x\n2|20|y\n3|30|z");
    CHECK(p.rows("select count(*) from m.clerk_open where actor >= '" + c + "' and actor <= '" + c + "'") == "3");
    CHECK(p.rows("select count(*) from m.clerk_open where actor < '" + c + "'") == "0");
    CHECK(p.rows("select m.clerk_debt('" + c + "')") == "60.5");

    // Two more, in other shards.
    const std::string d = p.rows("select m.clerk_new('Bob')"), e = p.rows("select m.clerk_new('Eve')");
    p.exec("insert into m.clerk_placed select a::uuid, 7, 7, 'both' from (values ('" + d + "'), ('" + e + "')) v(a)");
    p.settle();
    CHECK(p.rows("select count(*), count(distinct actor), sum(amount) from m.clerk_open") == "5|3|74.5");
    CHECK(p.rows("select id from m.clerk_open where actor = '" + d + "'") == "7");
    CHECK(p.rows("select o.id from m.clerk_open o join (select '" + e + "'::uuid as a) x on o.actor = x.a") == "7");
    CHECK(p.rows("select id from m.clerk_open where actor = null::uuid") == "");
    CHECK(p.lost() == "");

    // What is wrong with a message is known here, or it is not.
    std::string other = c;
    other.back() = other.back() == '0' ? '1' : '0';
    CHECK(p.error("select m.clerk_placed('" + other + "', 1, 1, 'x')") == "there is no such actor");
    CHECK(p.error("select m.clerk_debt('" + other + "')") == "there is no such actor");
    CHECK(p.rows("select count(*) from m.clerk_open where actor = '" + other + "'") == "0");
    CHECK(p.error("select m.clerk_placed(null, 1, 1, 'x')") == "an actor is wanted, and here is null");
    CHECK(p.error("select m.clerk_mailed('" + c + "', 1)") == "function m.clerk_mailed(unknown, integer) does not exist");
    p.exec("select m.clerk_placed('" + c + "', 9, -1, 'x')");       // a `reject` that nobody waits for
    p.exec("select m.clerk_wrong('" + c + "')");
    p.settle();
    CHECK(p.lost() == "wrong: division by zero");
    CHECK(p.rows("select m.clerk_debt('" + c + "')") == "60.5");
}

TEST_CASE("reeve shards: messages go with the transaction", "[reeve]")
{
    Place p("transaction");
    p.exec("create table letters (id int, clerk text); create table log (t text)");
    p.module(Clerk);
    const std::string c = p.rows("select m.clerk_new('Ann')");
    const auto ids = [&] {
        p.settle();
        return p.rows("select coalesce(string_agg(id::text, ',' order by id), '') from m.clerk_open");
    };
    p.exec("begin");
    p.exec("select m.clerk_placed('" + c + "', 1, 1, 'x')");
    CHECK(ids() == "");
    p.exec("commit");
    CHECK(ids() == "1");
    p.exec("begin");
    p.exec("select m.clerk_placed('" + c + "', 2, 1, 'x')");
    p.exec("rollback");
    CHECK(ids() == "1");
    p.exec("begin");
    p.exec("select m.clerk_placed('" + c + "', 3, 1, 'x')");
    p.exec("savepoint s");
    p.exec("select m.clerk_placed('" + c + "', 4, 1, 'x')");
    p.exec("rollback to s");
    p.exec("select m.clerk_placed('" + c + "', 5, 1, 'x')");
    p.exec("commit");
    CHECK(ids() == "1,3,5");
    p.exec("select m.three('" + c + "')");
    CHECK(ids() == "1,3,5,10,12");
    CHECK(p.error("select m.clerk_placed('" + c + "', 6, 1, 'x'), 1 / (random() * 0)::int") == "division by zero");
    CHECK(ids() == "1,3,5,10,12");
    // An actor of a transaction that is rolled back never was.
    p.exec("begin");
    const std::string d = p.rows("select m.clerk_new('Bob')");
    CHECK(p.rows("select m.clerk_called('" + d + "')") == "error: there is no such actor");
    p.exec("rollback");
    p.settle();
    CHECK(p.rows("select m.clerk_called('" + d + "')") == "error: there is no such actor");
}

TEST_CASE("reeve shards: a task calls and gets the answer", "[reeve]")
{
    Place p("task");
    p.exec("create table letters (id int, clerk text); create table log (t text)");
    p.module(Clerk);
    const std::string c = p.rows("select m.clerk_new('Ann')");
    p.exec("call m.place('" + c + "', 1, 5)");
    CHECK(p.rows("select id from m.clerk_open") == "1");
    CHECK(p.error("call m.place('" + c + "', 1, -5)") == "the amount must be positive");
    CHECK(p.error("begin; call m.place('" + c + "', 1, 5)") == "a task is run where a transaction goes on already");
    p.exec("rollback");
    // Nothing is held while the task waits, and each statement of it sees what others wrote meanwhile.
    p.exec("create table n (x int); insert into n values (0)");
    p.exec("create module w as $r$module w; use m; pub task go(c: actor) { call c.placed(50, 1, \"w\"); sql update n set x = x + 1; let a = value(sql select x from n); transaction { let b = value(sql select x from n); sql update n set x = $b + 1; } }$r$");
    p.exec("call w.go('" + c + "')");
    CHECK(p.rows("select x from n") == "2");
    p.exec("call m.made('Bob')");
    CHECK(p.rows("select t from log") == "2");                       // what it had sent was there before
    CHECK(p.error("call m.made('')") == "a clerk has a name");
    CHECK(p.rows("select t from log") == "2");
}

TEST_CASE("reeve shards: actions, timers, and another start", "[reeve]")
{
    Place p("restart");
    p.exec("create table log (t text)");
    p.module(Clerk);
    const std::string c = p.rows("select m.clerk_new('Ann')");
    p.exec("select m.clerk_placed('" + c + "', 1, 5, 'x'), m.clerk_placed('" + c + "', 2, 6, 'x')");
    p.exec("select m.clerk_paid('" + c + "', 2)");
    CHECK(p.settle() == 0);
    constexpr int64_t Day = 86'400'000;
    CHECK(p.pass(2 * Day) == 0);
    p.close();
    CHECK(p.rows("select id, amount from m.clerk_open") == "1|5");
    // The table is not there: it is tried again.
    CHECK(p.pass(Day) == 1);
    CHECK(p.rows("select count(*) from m.clerk_sent") == "0");
    p.exec("create table letters (id int, clerk text)");
    CHECK(p.pass(1100) == 1);
    CHECK(p.rows("select id, clerk = '" + c + "' from letters") == "1|t");
    CHECK(p.rows("select id from m.clerk_sent") == "1");
    CHECK(p.lost() == "");
    // The module's text is the version's, whatever the catalog has now.
    p.exec("drop module m");
    p.close();
    p.module(Clerk);
    CHECK(p.rows("select m.clerk_called('" + c + "')") == "Ann");
}

TEST_CASE("reeve shards: sending with the commit", "[reeve]")
{
    Place p("surely");
    p.exec("create table letters (id int, clerk text); create table log (t text); create table orders (id int)");
    p.module(Clerk);
    const std::string c = p.rows("select m.clerk_new('Ann')"), d = p.rows("select m.clerk_new('Bob')"), e = p.rows("select m.clerk_new('Eve')");
    const auto place = [](const std::string& a, int id) { return std::format("select m.clerk_placed('{}', {}, 1, 'x')", a, id); };
    const auto ids = [&](const std::string& a) { return p.rows("select coalesce(string_agg(id::text, ',' order by id), '') from m.clerk_open where actor = '" + a + "'"); };
    CHECK(p.rows("show actor_send") == "transactional");
    CHECK_THAT(p.error("set actor_send = perhaps"), ContainsSubstring("invalid value for parameter \"actor_send\""));

    // Nothing written: several shards at once, and the commit has waited for all.
    p.exec("begin; " + place(c, 1) + "; " + place(d, 1) + "; " + place(e, 1) + "; commit");
    CHECK(ids(c) + ids(d) + ids(e) == "111");
    // With rows of the database, the first actor of a transaction and its first messages among them.
    p.exec("begin; insert into orders values (2); " + place(c, 2) + "; " + place(d, 2) + "; commit");
    p.exec("begin; insert into orders values (3); " + place(c, 3) + "; rollback");
    p.exec("begin; insert into orders values (4); savepoint s; " + place(c, 4) + "; rollback to s; " + place(c, 5) + "; commit");
    p.exec("insert into m.clerk_placed select '" + e + "', id, 1, 'x' from orders");
    CHECK(ids(c) == "1,2,5");
    CHECK(ids(d) == "1,2");
    CHECK(ids(e) == "1,2,4");
    p.exec("begin; insert into orders values (6)");
    const std::string f = p.rows("select m.clerk_new('Fay')");
    p.exec(place(f, 6) + "; commit");
    CHECK(p.rows("select m.clerk_called('" + f + "')") == "Fay");
    CHECK(ids(f) == "6");

    // The statement has the error, and not the commit.
    p.exec("begin");
    const std::string never = p.rows("select m.clerk_new('Nobody')");
    p.exec("rollback");
    CHECK(p.error(place(never, 1)) == "there is no such actor");
    CHECK(p.error("insert into m.clerk_placed values ('" + never + "', 1, 1, 'x')") == "there is no such actor");
    p.exec("begin; savepoint s");
    const std::string back = p.rows("select m.clerk_new('Back')");
    p.exec(place(back, 1) + "; rollback to s");
    CHECK(p.error(place(back, 1)) == "there is no such actor");
    p.exec("rollback");
    p.exec("begin; insert into orders values (7)");
    CHECK(p.error(place(never, 1)) == "there is no such actor");
    p.exec("rollback");
    CHECK(p.rows("select count(*) from orders where id = 7") == "0");
    CHECK(p.lost() == "");

    // Rows of the outbox that the shards have come again and are passed over; those that they have not are carried.
    p.close();
    CHECK(ids(c) == "1,2,5");
    p.exec("begin; insert into orders values (8); " + place(c, 8) + "; " + place(d, 8) + "; " + place(c, 9));
    p.host.reset();                                      // a crash of the shards alone: the commit does not mind
    CHECK(p.error("commit") == "none");
    CHECK(ids(c) == "1,2,5,8,9");
    CHECK(ids(d) == "1,2,8");
    p.close();
    CHECK(ids(c) == "1,2,5,8,9");
    p.exec("begin; insert into orders values (10); " + place(c, 10) + "; commit");
    CHECK(ids(c) == "1,2,5,8,9,10");
    // Without a row of the database the commit is theirs, and fails.
    p.exec("begin; " + place(c, 11));
    CHECK(p.host->stop());
    CHECK(p.error("commit") == "the actors of this database have been stopped");
    p.host.reset();
    CHECK(ids(c) == "1,2,5,8,9,10");
}

TEST_CASE("reeve shards: a full actor, and sending that waits for nobody", "[reeve]")
{
    Place p("async");
    p.longest = 3;
    p.exec("create table letters (id int, clerk text); create table log (t text)");
    p.module(Clerk);
    const std::string c = p.rows("select m.clerk_new('Ann')");
    const auto place = [&](int id) { return std::format("select m.clerk_placed('{}', {}, 1, 'x')", c, id); };
    p.exec("begin; " + place(1) + "; " + place(2) + "; " + place(3));
    CHECK(p.error(place(4)) == "too many messages wait for this actor");
    p.exec("rollback");
    p.exec(place(5));
    CHECK(p.rows("select id from m.clerk_open") == "5");

    p.exec("begin");
    const std::string never = p.rows("select m.clerk_new('Nobody')");
    p.exec("rollback");
    p.exec("set actor_send = async");
    p.exec("select m.clerk_placed('" + never + "', 6, 2.5, 'y')");
    p.exec("begin; insert into log values ('a'); " + place(7) + "; commit");
    p.exec("select m.clerk_wrong('" + c + "')");
    p.settle();
    CHECK(p.rows("select id from m.clerk_open order by id") == "5\n7");
    const std::string all = "null|" + never + "|placed|[6, 2.5, \"y\"]|there is no such actor\nm|" + c + "|wrong|[]|division by zero";
    CHECK(p.rows("select module, actor, event, arguments, why from reeve_refused order by event") == all);
    p.close();
    CHECK(p.rows("select module, actor, event, arguments, why from reeve_refused order by event") == all);
    CHECK(p.rows("select count(*) from reeve_refused where at between '2026-01-01' and '2028-01-01'") == "2");
    // Whose module it is sees them, and that is whose rights its actions have: the schema alone does not say it.
    p.exec("create role r login; create role o login; alter schema m owner to r; alter function m.module() owner to o");
    auto s = p.db->session();
    Place::exec(s, "set session authorization r");
    CHECK(Place::rows(s, "select event from reeve_refused") == "");
    Place::exec(s, "set session authorization o");
    CHECK(Place::rows(s, "select event from reeve_refused") == "wrong");
    // One message that is to go surely takes the others along.
    p.exec("begin; set local actor_send = async; " + place(8) + "; set local actor_send = transactional; " + place(9) + "; commit");
    CHECK(p.rows("select count(*) from m.clerk_open where id in (8, 9)") == "2");
}

TEST_CASE("reeve shards: a try that has not begun outlives its server", "[reeve]")
{
    Place p("tries");
    p.exec("create table done (what text)");
    p.module(R"(module m;
pub actor a {
    pub event go(n: int);
    pub event stop(n: int);
    pub state said(what: text);
    on go(n) { do twice(n); do single(n); }
    on stop(n) { cancel twice(n); cancel single(n); }
    on twice.failed(n, why) { sql insert into said values ('failed ' || $n || ' ' || $why); }
    on single.failed(n, why) { sql insert into said values ('failed ' || $n || ' ' || $why); }
    on single.unknown(n) { sql insert into said values ('unknown ' || $n); }
    do twice(n: int) retry 1 { sql insert into done values ('twice ' || $n); }
    do single(n: int) once { sql insert into done values ('single ' || $n); }
}
)");
    const std::string a = p.rows("select m.a_new()");
    const auto done = [&] { return p.rows("select what from done order by what"); };
    p.exec("select m.a_go('" + a + "', 1)");
    p.host->rest();
    CHECK(p.host->waiting() == 2);
    (void)p.host->next();                                // about to begin, and the server is gone
    p.host.reset();
    CHECK(p.rows("select count(*) from m.a_said") == "0");
    CHECK(p.settle() == 2);
    CHECK(p.rows("select what from m.a_said") == "");
    CHECK(p.lost() == "");
    CHECK(done() == "single 1\ntwice 1");
    p.exec("select m.a_go('" + a + "', 2)");
    p.host->rest();
    p.close();                                           // in order
    CHECK(p.rows("select count(*) from m.a_said") == "0");
    CHECK(p.settle() == 2);
    CHECK(done() == "single 1\nsingle 2\ntwice 1\ntwice 2");
    // Withdrawn before it began, on either side of a start.
    p.exec("select m.a_go('" + a + "', 3)");
    p.exec("select m.a_stop('" + a + "', 3)");
    CHECK(p.settle() == 0);
    p.exec("select m.a_go('" + a + "', 4)");
    p.host->rest();
    p.host.reset();
    p.exec("select m.a_stop('" + a + "', 4)");
    CHECK(p.settle() == 0);
    p.host.reset();
    CHECK(p.rows("select count(*) from m.a_said") == "0");
    CHECK(p.settle() == 0);
    CHECK(done() == "single 1\nsingle 2\ntwice 1\ntwice 2");
}

TEST_CASE("reeve shards: a timer whose step fails comes once", "[reeve]")
{
    Place p("timer");
    p.module(R"(module m;
pub actor a {
    pub event set(after: interval);
    pub event add(n: int);
    pub state n(x: int);
    timer t(at: timestamptz);
    on set(after) { sql insert into t values (now() + $after); }
    on add(n) { sql insert into n values ($n); }
    on t(at) { sql insert into n values (1 / 0); }
}
)");
    const std::string a = p.rows("select m.a_new()");
    p.exec("select m.a_set('" + a + "', '1 hour')");
    p.settle();
    CHECK(p.pass(3'600'000) == 0);
    CHECK(p.lost() == "a timer: division by zero");
    CHECK(p.pass(3'600'000) == 0);
    p.exec("select m.a_add('" + a + "', 5)");
    CHECK(p.rows("select x from m.a_n where actor = '" + a + "'") == "5");
    CHECK(p.lost() == "a timer: division by zero");
}

TEST_CASE("reeve shards: a step without an end is refused, and the others go on (S10)", "[reeve][looks]")
{
    Place p("spin");
    p.step_limit = std::chrono::milliseconds(200);
    p.module(R"(module m;
pub actor a {
    pub event add(n: int); pub event spin(n: int); pub event slow(n: int); pub event rules(n: int);
    pub state had(n: int);
    rules { c(x) :- rules(x). c(x + 1) :- c(x). +had(x) :- c(x), x < 0. }
    on add(n) { sql insert into had values ($n); }
    on spin(n) { sql insert into had values ($n); while true { try { sql insert into had values ($n); } catch e { } } }
    on slow(n) { sql insert into had values ($n); let x = value(sql select count(*) from generate_series(1, 100000) a, generate_series(1, 100000) b where a.a + b.b < 0); }
    pub fn count() { return value(sql select count(*) from had); }
    pub fn forever() { while true { } }
}
pub task call_spin(x: actor) { call x.spin(7); }
pub task call_slow(x: actor) { call x.slow(8); }
pub task call_rules(x: actor) { call x.rules(9); }
)");
    std::vector<std::string> all;
    for (int i = 0; i < 6; i++) all.push_back(p.rows("select m.a_new()"));         // two of each shard
    for (const auto& a: all) p.exec("select m.a_add('" + a + "', 1)");
    const std::string& a = all[0];
    CHECK(p.error("call m.call_spin('" + a + "')") == "the step took longer than 200 ms, and was ended");
    CHECK(p.error("call m.call_slow('" + a + "')") == "the step took longer than 200 ms, and was ended");
    CHECK(p.error("select m.a_forever('" + a + "')") == "the step took longer than 200 ms, and was ended");
    CHECK_THAT(p.error("call m.call_rules('" + a + "')"), ContainsSubstring("the step took longer") || ContainsSubstring("have made more than"));
    CHECK(p.error("select reeve_actor_would('" + a + "', 'spin(3)')") == "the step took longer than 200 ms, and was ended");
    p.exec("select m.a_spin('" + a + "', 5)");
    p.exec("select m.a_add('" + a + "', 2)");
    CHECK(p.rows("select m.a_count('" + a + "')") == "2");
    for (const auto& b: all) CHECK(p.rows("select m.a_count('" + b + "')") == (b == a ? "2" : "1"));
    CHECK_THAT(p.lost(), ContainsSubstring("spin: the step took longer than 200 ms, and was ended"));
    // They are marked: whoever takes the queue again does not try them again.
    p.crash();
    const auto began = std::chrono::steady_clock::now();
    CHECK(p.rows("select m.a_count('" + a + "')") == "2");
    CHECK(std::chrono::steady_clock::now() - began < std::chrono::seconds(2));
    // A stop does not wait for the end of one, and refuses nothing.
    p.close();
    p.step_limit = {};
    CHECK(p.rows("select m.a_count('" + a + "')") == "2");
    const std::string was = p.lost();
    p.exec("set actor_send = async; select m.a_spin('" + a + "', 6)");
    const auto stops = std::chrono::steady_clock::now();
    p.close();
    CHECK(std::chrono::steady_clock::now() - stops < std::chrono::seconds(5));
    CHECK(p.rows("select m.a_count('" + a + "')") == "2");
    CHECK(p.lost() == was);
}

// Answers that were given stay true, though the programs take rows without saying which.
TEST_CASE("reeve shards: after a crash an actor has what it said that it has", "[reeve]")
{
    Place p("order");
    p.module(R"(module m;
pub actor a {
    pub event put(id: int); pub event pop(); pub event all();
    pub state s(id: int); pub state got(at: bigint, what: text);
    on put(id) { sql insert into s values ($id); }
    on pop() { let x = value(sql select id from s limit 1); sql delete from s where id = $x; sql insert into got values (${next_id()}, ${x as text}); }
    on all() { sql insert into got select ${next_id()}, string_agg(id::text, ' ') from s; }
}
)");
    const auto state = [&](const std::string& a) {
        return p.rows("select at, what from m.a_got where actor = '" + a + "' order by at") + "\n--\n" + p.rows("select id from m.a_s where actor = '" + a + "' order by id");
    };
    for (int n = 0; n < 4; n++) {
        const std::string a = p.rows("select m.a_new()");
        p.exec("select m.a_put('" + a + "', (i * 7919 + " + std::to_string(n) + ") % 1000) from generate_series(1, 40) i");
        // Till its state is written, and some more.
        p.exec("select m.a_put('" + a + "', 5000) from generate_series(1, 300)");
        for (int i = 0; i < 5; i++) p.exec("select m.a_pop('" + a + "')");
        p.exec("select m.a_all('" + a + "')");
        const std::string was = state(a);
        p.crash();
        CHECK(state(a) == was);
    }
}

TEST_CASE("reeve shards: names in SQL, and rights", "[reeve]")
{
    Place p("names");
    CHECK_THAT(p.error("create module as $r$module m; pub actor a { pub event e(); } pub fn a_e() { return 1; }$r$"), ContainsSubstring("SQL would know two things as `m.a_e`"));
    p.module("module m; pub actor a { pub event e(actor: text, n: int); pub event f(); pub state s(actor: text, n: int); on e(actor, n) { sql insert into s values ($actor, $n); } }");
    const std::string a = p.rows("select m.a_new()");
    p.exec("insert into m.a_e (actor_id, actor, n) values ('" + a + "', 'x', 1)");
    CHECK(p.rows("select actor, n from m.a_s where actor_id = '" + a + "'") == "x|1");
    p.exec("create role r login");
    auto s = p.db->session();
    Place::exec(s, "set session authorization r");
    CHECK(Place::rows(s, "select m.a_e('" + a + "', 'x', 2)") == "error: permission denied for schema m");
    p.exec("grant usage on schema m to r");
    CHECK(Place::rows(s, "insert into m.a_e values ('" + a + "', 'x', 2)") == "error: permission denied for view a_e");
    p.exec("grant insert on m.a_e to r");
    CHECK(Place::rows(s, "insert into m.a_e values ('" + a + "', 'x', 2)") == "");
    CHECK(p.rows("select count(*) from m.a_s") == "2");
    // The function that the views read by asks for the same rights.
    CHECK(Place::rows(s, "select * from reeve_state('m.a.s') as x(actor_id uuid, actor text, n int)") == "error: permission denied for view a_s");
    CHECK(Place::rows(s, "select * from reeve_state('m.' || 'a.s') as x(actor_id uuid, actor text, n int)") == "error: reeve_state takes the name of an actor's open state, \"module.actor.state\"");
    p.exec("create view seen as select n from m.a_s; grant select on seen to r");
    CHECK(Place::rows(s, "select count(*) from seen") == "2");
    // Another definition: what is gone goes, what stays keeps its rights.
    p.module("module m; pub actor a { pub event e(actor: text, n: int); pub state s(actor: text, n: int); on e(actor, n) { sql insert into s values ($actor, $n); } }");
    CHECK(Place::rows(s, "insert into m.a_e values ('" + a + "', 'x', 3)") == "");
    CHECK(p.error("select * from m.a_f") == "relation \"m.a_f\" does not exist");
    p.exec("drop view seen; drop module m");
    CHECK(p.error("select m.a_new()") == "schema \"m\" does not exist");
    auto plain = Database::open();
    REQUIRE(plain);
    Place::exec(*plain, "create module as $r$module m; pub actor a { }$r$");
    CHECK_THAT(Place::rows(*plain, "select m.a_new()"), ContainsSubstring("this database has no actors"));
}

TEST_CASE("reeve shards: a new version comes to the actors that there are", "[reeve][versions]")
{
    Place p("versions");
    const auto text = [](std::string_view items, std::string_view name = "m") { return std::format("module {};\n{}", name, items); };
    const std::string v1 = R"(pub actor till {
    pub event put(n: int);
    pub state sum(total: int);
    state seen(n: int);
    on new(n: int) { sql insert into sum values ($n); }
    on put(n) { sql update sum set total = total + $n; sql insert into seen values ($n); }
    pub fn version() { return 1; }
})";
    p.module(text(v1));
    CHECK(p.rows("select count(*) from m.till_sum") == "0");
    p.exec("create table tills(k int, a uuid)");
    p.exec("insert into tills select x, m.till_new(x * 100) from generate_series(1, 5) x");
    p.settle();
    CHECK(p.rows("select k, total from m.till_sum join tills on a = actor order by k") == "1|100\n2|200\n3|300\n4|400\n5|500");
    const auto one = [&](std::string_view q) { return p.rows(std::format("{} from tills where k = 1", q)); };

    // The same states and more: nothing to say, and who asks after it meets the new one.
    std::string v2 = v1;
    const auto put = [](std::string& s, std::string_view what, std::string_view with) {
        REQUIRE(s.find(what) != std::string::npos);
        s.replace(s.find(what), what.size(), with);
    };
    put(v2, "return 1", "return 2");
    put(v2, "total: int)", "total: int, note: text?)");
    put(v2, "set total = total + $n;", "set total = total + $n, note = 'v2';");
    p.module(text(v2));
    CHECK(one("select m.till_version(a)") == "2");
    p.exec("select m.till_put(a, 1) from tills where k = 1");
    p.settle();
    CHECK(p.rows("select k, total, note from m.till_sum join tills on a = actor order by k") == "1|101|v2\n2|200|null\n3|300|null\n4|400|null\n5|500|null");
    CHECK(p.lost() == "");

    // Something would be lost: refused, with the place, and all stays.
    std::string v3 = v2;
    put(v3, "pub state sum(total: int, note: text?);", "pub state sum(cents: bigint);");
    put(v3, "return 2", "return 3");
    put(v3, "set total = total + $n, note = 'v2'", "set cents = cents + $n * 100");
    {
        auto r = p.db->exec("create or replace module as $reeve$" + text(v3) + "$reeve$");
        REQUIRE_FALSE(r);
        CHECK(sqlstate(r.error()) == "55000");
        CHECK(sql_message(r.error()) == "line 2:11: 5 actors of `m.till` have a state `sum` that has no place in this version");
        CHECK(sql_hint(r.error()) == "write `on upgrade(sum) { .. }`, which gets its rows, or keep it: a new column that may be null does no harm");
        CHECK(sql_position(r.error()) > 0);
    }
    CHECK(one("select m.till_version(a)") == "2");
    // With a handler it goes, in a transaction with a message to the new version; one that is rolled back changes nothing.
    put(v3, "on put(", "on upgrade(sum) { for r in sum { if r.total = 300 { reject(\"three\"); } sql insert into sum values (${r.total} * 100); } }\n    on put(");
    put(v3, "r.total = 300", "r.total == 300");
    p.exec("begin");
    p.module(text(v3));
    CHECK(p.rows("select actor from m.till_sum").starts_with("error: the actor "));
    p.exec("rollback");
    CHECK(one("select m.till_version(a)") == "2");
    p.exec("begin");
    p.module(text(v3));
    p.exec("select m.till_put(a, 1) from tills where k = 2");
    p.exec("commit");
    p.settle();
    CHECK(p.rows("select k, m.till_version(a) from tills order by k") == "1|3\n2|3\n3|2\n4|3\n5|3");
    CHECK(p.lost() == "upgrade: three");
    // The one that could not is what it was, and says so where all are asked.
    const auto all = "select k, cents from m.till_sum join tills on a = actor order by k";
    CHECK(p.error(all).ends_with("has another version of `m`, whose state `sum` has no column `cents bigint`"));
    p.exec("select m.till_put(a, 7) from tills where k = 3");
    p.settle();
    // After another start too: it is not tried again by that.
    p.close();
    CHECK(p.rows("select k, m.till_version(a) from tills order by k") == "1|3\n2|3\n3|2\n4|3\n5|3");
    CHECK(p.lost() == "upgrade: three");
    // What it has must have a place too, for as long as it is there.
    std::string without = v3;
    put(without, "on upgrade(sum) {", "fn unused(sum) {");
    CHECK(p.error("create or replace module as $reeve$" + text(without) + "$reeve$").contains("an actor of `m.till` has a state `sum` that has no place in this version"));
    // The next version is tried from there, with what it had taken meanwhile.
    std::string v4 = v3;
    put(v4, "if r.total == 300 { reject(\"three\"); }", "");
    put(v4, "return 3", "return 4");
    p.module(text(v4));
    CHECK(p.rows("select k, m.till_version(a) from tills order by k") == "1|4\n2|4\n3|4\n4|4\n5|4");
    CHECK(p.rows(all) == "1|10100\n2|20100\n3|30700\n4|40000\n5|50000");

    // A module that it uses changes.
    p.module("module lib; pub fn rate() { return 1; }");
    std::string v5 = v4;
    put(v5, "return 4", "return lib.rate()");
    p.module("module m;\nuse lib;\n" + v5);
    CHECK(one("select m.till_version(a)") == "1");
    p.module("module lib; pub fn rate() { return 10; }");
    CHECK(one("select m.till_version(a)") == "10");

    // Dropped, and made again: the actors live on.
    p.exec("drop module m");
    p.exec("select 1");
    p.settle();
    CHECK(p.error("create module as $reeve$" + text("pub actor till { state other(n: int); }") + "$reeve$").contains("5 actors of `m.till` have a state `sum` that has no place in this version"));
    p.module(text(v4));
    CHECK(one("select m.till_version(a)") == "4");
    CHECK(p.rows(all) == "1|10100\n2|20100\n3|30700\n4|40000\n5|50000");
    // Without its actor they stay as they are, and nothing asks.
    p.module(text("pub fn f() { return 1; }"));
    p.settle();
    p.module(text(v4));
    CHECK(p.rows(all) == "1|10100\n2|20100\n3|30700\n4|40000\n5|50000");
    CHECK(p.lost() == "upgrade: three");

    // A start tries nothing again, with one actor and more shards too.
    {
        Place q("once-tried");
        const auto counts = [](int n, std::string_view more) {
            return std::format("module m; pub actor a {{ pub event add(); state s{}(n: int); on new() {{ sql insert into s{} values (1); }} on add() {{ sql update s{} set n = n + 1; }} pub fn v() {{ return {}; }} {} }}", n, n, n, n, more);
        };
        q.module(counts(1, ""));
        q.exec("create table t as select m.a_new() as a");
        q.settle();
        q.module(counts(2, "on upgrade(s1) { for r in s1 { if r.n == 1 { reject(\"one\"); } sql insert into s2 values (${r.n}); } }"));
        CHECK(q.rows("select m.a_v(a) from t") == "1");
        q.exec("select m.a_add(a) from t");             // now it would go
        q.settle();
        for (int i = 0; i < 2; i++) {
            q.close();
            CHECK(q.rows("select m.a_v(a) from t") == "1");
            CHECK(q.lost() == "upgrade: one");
        }
    }
}

TEST_CASE("reeve shards: an actor has the library's texts that its module was defined with", "[reeve][versions][kept]")
{
    Place p("library");
    const auto library = [&](std::string_view said) {
        DatalogLibrary r;
        r.names = {"words"};
        r.text = [text = std::format(".comp Say<T>(on(x: T)) {{ .decl say(x: T, w: symbol) say(x, \"{}\") :- on(x). }}", said)](std::string_view) { return std::optional(text); };
        p.db->set_library(std::move(r));
    };
    const std::string text = R"(module m;
pub actor a {
    pub event go(n: int);
    pub state said(n: int, w: text);
    rules {
        .use words
        .decl gone(n: int)
        gone(n) :- go(n).
        .init w = words.Say<int>(gone)
        +said(n, w) :- w.say(n, w).
    }
}
)";
    library("one");
    p.module(text);
    const std::string a = p.rows("select m.a_new()");
    const auto go = [&](int n) {
        p.exec(std::format("select m.a_go('{}', {})", a, n));
        p.settle();
        return p.rows(std::format("select w from m.a_said where n = {}", n));
    };
    CHECK(go(1) == "one");
    // Another library at the server is nothing to the module, nor to its actors after a start, when they are made of the file of their version.
    library("two");
    CHECK(go(2) == "one");
    p.close();
    CHECK(go(3) == "one");
    p.crash();
    CHECK(go(4) == "one");
    // The same text with other texts of the library is another version, and the actor goes over to it.
    p.module(text);
    CHECK(go(5) == "two");
    p.close();
    p.db->set_library({});
    CHECK(go(6) == "two");
    CHECK(p.rows("select string_agg(w, ',' order by n) from m.a_said") == "one,one,one,one,two,two");
    CHECK(p.lost() == "");
}

TEST_CASE("reeve shards: why, and what if, of an actor that lives", "[reeve][looks]")
{
    Place p("looks");
    p.module(R"(module m;
pub actor a {
    pub event go(n: int);
    state had(n: int);
    timer due(at: timestamptz, n: int);
    rules {
        +had(n) :- go(n).
        +due(t + 60000000, n) :- go(n), now(t).
        .decl twice(n: int)
        twice(2 * n) :- had(n).
        tell(n) :- twice(n), +had(_).
    }
    do tell(n: int) once { }
}
)");
    const std::string a = p.rows("select m.a_new()"), none = "00000000-0000-0000-0000-000000000000";
    p.exec("select m.a_go('" + a + "', 4)");
    p.settle();
    const auto why = [&](const std::string& of) { return p.rows("select reeve_actor_why('" + a + "', '" + of + "')"); };
    const auto would = [&](const std::string& of) { return p.rows("select reeve_actor_would('" + a + "'::uuid, '" + of + "')->'came'"); };
    CHECK(why("twice(8)") == "twice(8)  by line 10: twice(2 * n) :- had(n).\n  had(4)  given\n");
    CHECK(why("had(5)").starts_with("no had(5)"));
    const std::string came = would("go(5)");
    CHECK_THAT(came, ContainsSubstring("had(5)"));
    CHECK_THAT(came, ContainsSubstring("twice(10)"));
    CHECK_THAT(came, ContainsSubstring("due(\\\"20"));
    CHECK(would("go(5)") == came);
    CHECK(why("had(5)").starts_with("no had(5)"));
    CHECK(p.error("select reeve_actor_why('" + none + "', 'had(5)')") == "there is no such actor");
    CHECK(p.error("select reeve_actor_would('no', 'had(5)')") == "there is no such actor");
    CHECK(p.rows("select reeve_actor_why(null, 'had(5)') is null") == "t");
    // Only for whoever may define the module.
    p.exec("create role r login; create role o login; grant usage on schema m to r; alter function m.module() owner to o");
    auto s = p.db->session();
    const std::string ask = "select reeve_actor_why('" + a + "', 'twice(8)') is not null", what = "select reeve_actor_would('" + a + "', 'go(1)') is not null";
    Place::exec(s, "set session authorization r");
    CHECK(Place::rows(s, ask) == "error: must be owner of module m");
    CHECK(Place::rows(s, what) == "error: must be owner of module m");
    Place::exec(s, "set session authorization o");
    CHECK(Place::rows(s, ask) == "t");
    CHECK(Place::rows(s, what) == "t");
    // It is so after a start too, and in a transaction that only reads.
    p.close();
    p.exec("begin read only");
    CHECK(p.rows(ask) == "t");
    p.exec("commit");
}

TEST_CASE("reeve shards: rules that an actor has learnt", "[reeve][versions][texts]")
{
    Place p("learnt");
    p.db->set_library({[](std::string_view name) { return name == "words" ? std::optional<std::string>("// Which.\n.comp Say<T>(on(x: T)) {\n    .decl say(x: T, w: symbol) key x\n    say(x, \"it\") :- on(x).\n}\n") : std::nullopt; }, {"words"}});
    const std::string head = R"(module m;
pub actor house {
    pub event told(room: text); pub event learn(name: text, rules: text);
    pub state hot(room: text); pub state log(what: text);
    rules {
        .use words
        +hot(r) :- told(r).
        +sys_program(n, t) :- learn(n, t).
        -sys_program(n, t) :- learn(n, u), sys_program(n, t), t != u.
    }
    do warn(room: text) once { log(room); }
    )";
    p.module(head + "}");
    const std::string h = p.rows("select m.house_new()");
    p.exec("select m.house_learn('" + h + "', 'w', '.decl seen(r: text) state +seen(r) :- told(r). +log(r) :- +seen(r), hot(r).')");
    p.exec("select m.house_told('" + h + "', 'hall')");
    p.settle();
    const auto log = [&] { return p.rows("select what from m.house_log order by what"); };
    CHECK(log() == "hall");
    p.exec("select m.house_learn('" + h + "', 'w', 'warn(r) :- told(r), seen(r). +log(cat(r, \" again\")) :- told(r), hot(r).')");
    // `seen` stays declared, without its rule.
    p.exec("select m.house_told('" + h + "', 'hall')");
    CHECK(p.settle() == 1);
    CHECK(log() == "hall\nhall again");
    p.exec("select m.house_learn('" + h + "', 's', '.use words .init s = words.Say<text>(hot) +log(w) :- told(r), s.say(r, w).')");
    p.exec("select m.house_learn('" + h + "', 'w', 'warn(r) :- tolt(r).')");
    p.settle();
    const std::string no = "m|" + h + R"(|sys_program|["w", "warn(r) :- tolt(r)."]|{w}:1:12: there is no relation `tolt` (is `told` meant?))";
    const auto refused = [&] { return p.rows("select module, actor, event, arguments, why from reeve_refused"); };
    CHECK(refused() == no);
    // The old text is there still, in another version of the module, after a crash, and after a start.
    p.module(head + "pub event more(); }");
    p.settle();
    CHECK(refused() == no);
    p.exec("select m.house_told('" + h + "', 'hall')");
    CHECK(p.settle() == 1);
    p.crash();
    p.exec("select m.house_told('" + h + "', 'hall')");
    CHECK(p.settle() == 1);
    p.close();
    p.exec("select m.house_told('" + h + "', 'hall')");
    CHECK(p.settle() == 1);
    CHECK(refused() == no);
    CHECK(p.rows("select reeve_actor_why('" + h + "', 'log(\"hall again\")')") == "log(\"hall again\")  given\n");
}

TEST_CASE("reeve shards: versions that the shards were not told come with the next start", "[reeve][versions]")
{
    Place p("late-versions");
    const auto text = [](int n) { return std::format("module m; pub actor a {{ state s(n: int); on new() {{ sql insert into s values ({}); }} pub fn v() {{ return {}; }} pub fn held() {{ return value(sql select n from s); }} }}", n, n); };
    p.module(text(1));
    p.exec("create table t as select m.a_new() as a from generate_series(1, 20)");
    p.settle();
    // Committed where the shards are not: as after a crash between the two.
    p.close();
    p.away = true;
    p.module(text(2));
    p.away = false;
    CHECK(p.rows("select distinct m.a_v(a), m.a_held(a) from t") == "2|1");
    CHECK(p.lost() == "");
}

namespace {
size_t resident_mb()
{
    std::ifstream in("/proc/self/statm");
    size_t all = 0, resident = 0;
    in >> all >> resident;
    return resident * size_t(::sysconf(_SC_PAGESIZE)) >> 20;
}
}

// A version that no actor has is not kept in memory: 80 of them took 400 MB.
TEST_CASE("reeve shards: many versions of a module", "[reeve][versions]")
{
    Place p("many");
    const auto version = [&](int n) { p.module(std::format("module m; pub actor a {{ pub event add(n: int); pub state s(n: int, v: int); on add(n) {{ sql insert into s values ($n, {}); }} }}", n)); };
    version(0);
    std::vector<std::string> all;
    for (int i = 0; i < 6; i++) all.push_back(p.rows("select m.a_new()"));
    size_t was = 0;
    for (int n = 1; n <= 100; n++) {
        version(n);
        for (const auto& a: all) p.exec(std::format("select m.a_add('{}', {})", a, n));
        p.settle();
        if (n == 20) was = resident_mb();
    }
    CHECK(resident_mb() < was + 150);
    CHECK(p.rows("select count(*), count(distinct v) from m.a_s") == "600|100");
    CHECK(p.lost() == "");
}

// The session of an action is its module's owner's, and no statement makes it another's.
TEST_CASE("reeve shards: an action is no way to other rights", "[reeve]")
{
    Place p("owner");
    p.exec("create role clerk login; create role boss login superuser; grant create on schema public to clerk; create table secret (x int); insert into secret values (42)");
    p.exec("do $$ begin execute 'grant create on database ' || quote_ident(current_database()) || ' to clerk'; end $$");
    auto s = p.db->session();
    Place::exec(s, "set session authorization clerk");
    Place::exec(s, "create table told (at serial, what text)");
    Place::exec(s, R"(create function reset() returns int language plpgsql as $$ begin reset session authorization; return 1; end $$)");
    Place::exec(s, R"(create module as $reeve$module c;
pub actor a {
    pub event go(q: text);
    on go(q) { do run(q); }
    do run(q: text) once {
        try { let x = value(sql_text(q)); } catch e { sql insert into told (what) values ($e.message); }
        sql insert into told (what) select current_user || ' ' || session_user;
        try { let x = value(sql select x from secret); sql insert into told (what) values ('read it'); } catch e { sql insert into told (what) values ($e.message); }
    }
}
$reeve$)");
    const std::string a = p.rows("select c.a_new()");
    for (const char* q: {"select set_config('session_authorization', 'boss', false)", "select set_config('role', 'boss', false)", "select reset()", "select set_config('session_authorization', 'memoria', false)"}) {
        INFO(q);
        p.exec("truncate told");
        p.exec(std::format("select c.a_go('{}', $q${}$q$)", a, q));
        p.settle();
        CHECK_THAT(p.rows("select what from told order by at"), !ContainsSubstring("read it") && ContainsSubstring("clerk clerk\npermission denied for table secret"));
    }
}

// What is lost or damaged is told. The worst is a server that goes on as if there had been nothing.
TEST_CASE("reeve shards: files that are damaged or gone", "[reeve]")
{
    Place p("files");
    p.module(R"(module m;
pub actor a { pub event add(n: int); pub state s(n: int); on add(n) { sql insert into s values (${n + 4000}); } }
)");
    const std::string a = p.rows("select m.a_new()");
    p.exec("select m.a_add('" + a + "', 1)");
    p.settle();
    p.close();
    const fs::path good = p.path.string() + ".good";
    fs::remove_all(good);
    fs::copy(p.path, good, fs::copy_options::recursive);
    const auto edit = [&](const fs::path& f, auto&& change) {
        std::ifstream in(f, std::ios::binary);
        std::string all{std::istreambuf_iterator<char>(in), {}};
        in.close();
        change(all);
        std::ofstream(f, std::ios::binary | std::ios::trunc) << all;
    };
    // The host is asked for by itself: a session's hook would say "no actors" too.
    const auto open = [&]() -> std::string {
        auto h = ActorHost::open(p.path.string(), {.shards = 3, .pin = false});
        if (h) return "none";
        return std::string(h.error().message());
    };
    const auto again = [&] {
        p.host.reset();
        fs::remove_all(p.path);
        fs::copy(good, p.path, fs::copy_options::recursive);
    };
    CHECK_THAT((fs::remove(p.path / "shards.data"), open()), ContainsSubstring("shards.data is gone or empty, and there were actors in it"));
    CHECK(ActorHost::there(p.path.string()));
    again();
    CHECK_THAT((fs::resize_file(p.path / "shards.data", 0), open()), ContainsSubstring("shards.data is gone or empty"));
    again();
    CHECK_THAT((fs::remove(p.path / "key"), open()), ContainsSubstring("the key of their identifiers is gone"));
    again();
    CHECK_THAT((edit(p.path / "key", [](std::string& k) { k[5] ^= 1; }), open()), ContainsSubstring("key is damaged"));
    CHECK_THAT((edit(p.path / "key", [](std::string& k) { k.resize(32); }), open()), ContainsSubstring("key is damaged"));
    // Making that was cut before anybody had an actor begins anew.
    fs::remove_all(p.path);
    CHECK(open() == "none");
    fs::rename(p.path / "key", p.path / "key.new");
    CHECK(open() == "none");
    fs::rename(p.path / "key", p.path / "key.new");
    fs::resize_file(p.path / "shards.data", 0);
    CHECK(open() == "none");
    // A module's text with another number in it is a program too. The database has the right one, and it is written anew.
    again();
    for (const auto& f: fs::directory_iterator(p.path / "modules")) edit(f.path(), [](std::string& t) { t[t.find("4000")] = '9'; });
    p.away = true;                                                                 // nobody defines it meanwhile
    {
        auto h = ActorHost::open(p.path.string(), {.shards = 3, .pin = false});
        REQUIRE(h);
        p.away = false;
        p.host = *h;
        CHECK_THAT(p.rows("select n from m.a_s where actor = '" + a + "'"), ContainsSubstring("is damaged"));
    }
    p.host.reset();
    CHECK(p.rows("select n from m.a_s where actor = '" + a + "'") == "4001");
    p.close();
    fs::remove_all(good);
}
