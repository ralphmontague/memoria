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

// A database that follows another one by its commands (docs/replication-ddl-design.md,
// sections 3 and 4). What the commands of every statement come to is looked at by the runs
// of the SQL tests with a mirror (MEMORIA_SQL_MIRROR); here are the commands themselves,
// the ways a transaction is cut, ends or is damaged, and a follower that becomes a leader.

#include "../../dsl-engine/sql/lib/storage/follower.hpp"
#include "../../dsl-engine/sql/lib/session/internal.hpp"

#include <memoria/sql/datalog.hpp>
#include <memoria/memoria.hpp>

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <filesystem>
#include <format>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include <unistd.h>

using namespace memoria;
using namespace memoria::sql;

namespace {

using Raw = std::vector<uint8_t>;

struct File {
    std::string path;
    File()
    {
        static std::atomic<int> n{0};
        path = (std::filesystem::temp_directory_path() / std::format("follower_{}_{}.mdb", ::getpid(), n++)).string();
        std::filesystem::remove(path);
    }
    ~File() { std::filesystem::remove(path); }
};

Database opened(const std::string& path)
{
    auto r = Database::open(path, StoreKind::oltp);
    if (!r) FAIL(to_string(r.error()));
    return std::move(*r);
}

Storage& storage(const Database& db) { return *DatabaseAccess::engine(db).st; }

void exec(Database& db, const std::string& text)
{
    INFO(text.substr(0, 300));
    if (auto r = db.exec(text); !r) FAIL(to_string(r.error()));
}

std::string error_of(Database& db, const std::string& text)
{
    INFO(text.substr(0, 300));
    auto r = db.exec(text);
    REQUIRE_FALSE(r);
    return to_string(r.error());
}

std::string ask(Database& db, const std::string& q)
{
    INFO(q);
    auto s = db.prepare(q);
    if (!s) FAIL(to_string(s.error()));
    std::string out;
    for (;;) {
        auto more = s->step();
        if (!more) FAIL(to_string(more.error()));
        if (!*more) return out;
        if (!out.empty()) out += "; ";
        for (size_t i = 0; i < s->column_count(); i++) out += (i ? "," : "") + format(s->column(i)).value_or("null");
    }
}

std::string difference(Database& a, Database& b)
{
    auto d = Follower::difference(storage(a), storage(b));
    if (!d) FAIL(to_string(d.error()));
    return *d;
}

// What a database's transactions come to: the bytes of the one that runs, and how the
// ones before ended.
struct Heard final: CommandSink {
    size_t size = 1 << 20;
    Raw now;                    // of the transaction that runs
    std::vector<Raw> ended;     // the committed ones
    size_t pieces{}, largest{}, drops{};
    bool last{}, some{};        // of the transaction that runs: its last piece came; one came
    std::function<Expected<void>()> refuse;

    Expected<void> piece(Storage&, std::span<const uint8_t> bytes, bool l) override
    {
        CHECK_FALSE(last);
        some = true;
        if (refuse) { LOGOS_TRY_VOID(refuse()); }
        pieces++;
        largest = std::max(largest, bytes.size());
        now.insert(now.end(), bytes.begin(), bytes.end());
        last = l;
        return {};
    }
    void committed() noexcept override
    {
        CHECK(last);
        ended.push_back(std::exchange(now, {}));
        last = some = false;
    }
    void dropped() noexcept override
    {
        CHECK(some);
        now.clear();
        last = some = false;
        drops++;
    }
    size_t piece_bytes() const noexcept override { return size; }
};

// Two databases of one content, and what the first says of its transactions.
struct Pair {
    File fa, fb;
    std::optional<Database> a, b;
    Heard* heard{};
    std::optional<Follower> follower;

    explicit Pair(const std::string& setup = "")
    {
        a.emplace(opened(fa.path));
        if (!setup.empty()) exec(*a, setup);
        a.reset();
        std::filesystem::copy_file(fa.path, fb.path);
        a.emplace(opened(fa.path));
        b.emplace(opened(fb.path));
        auto h = std::make_unique<Heard>();
        heard = h.get();
        storage(*a).tell(std::move(h));
        follower.emplace(storage(*b));
    }
    ~Pair()
    {
        if (a) storage(*a).tell(nullptr);
        follower.reset();
    }
    Pair(const Pair&) = delete;

    // The transactions since the last time, in pieces of `size` bytes.
    void follow(size_t size = 1 << 20)
    {
        for (const auto& t: std::exchange(heard->ended, {})) {
            for (size_t at = 0;; at += size) {
                const size_t n = std::min(size, t.size() - at);
                const bool last = at + n == t.size();
                if (auto r = follower->piece({t.data() + at, n}, last); !r) FAIL(follower->trace() + ": " + to_string(r.error()));
                if (last) break;
            }
            trace = follower->trace();
            if (auto r = follower->commit(); !r) FAIL(to_string(r.error()));
        }
    }
    std::string trace;   // of the last transaction followed

    // The statements as one transaction, what they come to, and the two databases the same.
    std::string told(const std::string& text)
    {
        exec(*a, text);
        REQUIRE(heard->ended.size() == 1);
        follow();
        CHECK(difference(*a, *b) == "");
        return trace;
    }
};

// The RID of a relation's object.
uint64_t rid(Database& db, const std::string& name)
{
    const auto& c = storage(db).catalog();
    const std::string key = rel_key(*c.schema_oid("public"), name);
    if (auto t = c.table(key)) return t->oid;
    if (const auto* i = c.index(key)) return i->oid;
    FAIL("no relation " + name);
    return 0;
}

}

TEST_CASE("follower: what a statement is told as", "[sql][follower]")
{
    Pair p("create table h (a int, s text); create index hs on h (s); create table k (id int primary key, s text);"
           "create sequence q; create table x (a int); create index xe on x ((a * 2)) where a > 10; insert into h values (1, 'one')");
    const auto h = rid(*p.a, "h"), k = rid(*p.a, "k"), x = rid(*p.a, "x");
    const auto ctr = [&](const std::string& name) { return storage(*p.a).catalog().table(rel_key(*storage(*p.a).catalog().schema_oid("public"), name))->ctr; };
    const auto ictr = [&](const std::string& name) { return storage(*p.a).catalog().index(rel_key(*storage(*p.a).catalog().schema_oid("public"), name))->ctr; };

    CHECK(p.told("insert into h values (2, 'two')") == std::format("put row 2 of {}", h));
    CHECK(p.told("update h set s = 'uno' where a = 1") == std::format("change rows 1 of {}, columns 2; check", h));
    CHECK(p.told("delete from h where a = 2") == std::format("drop rows 1 of {}; check", h));
    // A row's RID is not given again, and the follower does not give it either.
    CHECK(p.told("insert into h values (3, 'three')") == std::format("put row 3 of {}", h));
    CHECK(p.told("insert into h select i, 'n' || i from generate_series(4, 5) i") == std::format("put row 4 of {}; put row 5 of {}", h, h));
    const auto as = p.told("create table c as select i, 'n' || i as s from generate_series(1, 7) i");
    INFO(as);
    CHECK(as.find(std::format("; append rows 7 of {0}; objects +1 +{0}", rid(*p.a, "c"))) != std::string::npos);
    // A clustered table's row is found by its key, a new key moves it.
    CHECK(p.told("insert into k values (7, 'x')") == std::format("put row 7 of {}", k));
    CHECK(p.told("update k set id = -5") == std::format("drop rows 1 of {}; put row -5 of {}; check", k, k));
    CHECK(p.told("truncate h") == std::format("empty table of {}", h));
    CHECK(p.told("select nextval('q')").starts_with("set sequence "));
    // The keys that are computed come with the row, those of columns do not.
    CHECK(p.told("insert into x values (11)") == std::format("index keys of {}; put row 1 of {}", ictr("xe"), x));
    CHECK(p.told("insert into x values (1)") == std::format("put row 2 of {}", x));
    CHECK(p.told("update x set a = 12 where a = 11") == std::format("change rows 1 of {1}, columns 1; index keys of {0}; check", ictr("xe"), x));
    CHECK(p.told("delete from x where a = 12") == std::format("drop rows 1 of {1}; index keys of {0}; check", ictr("xe"), x));
    // DDL: a document is told in its last form, after the container it names.
    const auto made = p.told("create index ha on h (a)");
    CHECK(made.starts_with(std::format("make container {}; objects +", ictr("ha"))));
    CHECK(made.ends_with(std::format("fill index {} of {}", ictr("ha"), h)));
    CHECK(p.told("begin; alter table h rename to h2; alter table h2 rename a to b; comment on table h2 is 'c'; commit").starts_with("objects "));
    CHECK(p.told("drop index ha").starts_with("drop container "));
    // The table's document comes before what the statement does to its rows, a dropped object's RID is skipped.
    const auto fresh = p.told("begin; create table f1 (a int); drop table f1; create table f2 (a int); truncate f2; insert into f2 values (1); commit");
    INFO(fresh);
    CHECK(fresh.find(std::format("+{0}; empty table of {0}; put row 1 of {0}", rid(*p.a, "f2"))) != std::string::npos);
    CHECK(p.told("begin; create table f3 (a int); drop table f3; commit").find("objects") != std::string::npos);
    // A transaction that wrote nothing is not told of, nor one of the session's own tables.
    exec(*p.a, "select * from h2; begin; commit; create temp table tt (a int primary key, s text); insert into tt values (1, 'x'); drop table tt");
    CHECK(p.heard->ended.empty());
    CHECK(p.heard->pieces > 0);
    CHECK(ctr("x") != 0);
}

TEST_CASE("follower: the commands' bytes", "[sql][follower]")
{
    Pair p("create table h (a int, b int); create sequence q");
    const auto one = [&](const std::string& text) {
        exec(*p.a, text);
        REQUIRE(p.heard->ended.size() == 1);
        return std::exchange(p.heard->ended, {})[0];
    };
    const auto h = rid(*p.a, "h");
    REQUIRE(h < 128);
    const Raw put = one("insert into h values (5, 6)");
    // The length, the command, the table, no old row, the RID 1, the row.
    REQUIRE(put.size() > 5);
    CHECK(Raw(put.begin(), put.begin() + 5) == Raw{uint8_t(put.size() - 1), uint8_t(storage_impl::Command::put_row), uint8_t(h), 0, 2});
    const Raw moved = one("update h set b = 7");
    // The command, the table, one column, the second; the RID 1 after 0, a row of one integer; then the mark.
    CHECK(Raw(moved.begin(), moved.begin() + 7) == Raw{22, uint8_t(storage_impl::Command::change_rows), uint8_t(h), 1, 1, 0, 16});
    REQUIRE(moved.size() == 33);
    CHECK(moved[15] == 7);
    CHECK(Raw(moved.begin() + 23, moved.begin() + 25) == Raw{9, uint8_t(storage_impl::Command::check)});
    const Raw gone = one("delete from h");
    CHECK(gone.size() == 14);
    CHECK(Raw(gone.begin(), gone.begin() + 6) == Raw{3, uint8_t(storage_impl::Command::drop_rows), uint8_t(h), 0, 9, uint8_t(storage_impl::Command::check)});
    CHECK(one("truncate h") == Raw{2, uint8_t(storage_impl::Command::empty_table), uint8_t(h)});
}

TEST_CASE("follower: a transaction in pieces of any size", "[sql][follower]")
{
    static const char* const work =
        "begin;"
        "create table t (id int primary key, a int unique, s text, j jsonb);"
        "create index ts on t (s); create index tj on t using gin (j); create index te on t (lower(s)) where a > 2;"
        "insert into t select i, i * 10, repeat('x', i * 7), jsonb_build_object('k', i) from generate_series(1, 60) i;"
        "insert into t values (100, 1, 'l', jsonb_build_object('large', repeat('large', 9000)));"
        "update t set s = 'Y' || s where id % 7 = 0; delete from t where id % 5 = 0; update t set id = id + 1000 where id = 100;"
        "create table u as select a, s from t; alter table u add column n int default 4; alter table t drop column j;"
        "savepoint p; insert into u values (-1, 'gone'); delete from u where a = 10; rollback to p;"
        "create sequence q start 5; select nextval('q');"
        "alter table t rename to v; alter table u rename to t; alter table v rename to u;"
        "commit";
    for (const size_t size: {size_t(1), size_t(2), size_t(7), size_t(1000), size_t(1) << 20}) {
        INFO(size);
        Pair p;
        // As the leader cuts it, and as the follower gets it.
        p.heard->size = size;
        exec(*p.a, work);
        REQUIRE(p.heard->ended.size() == 1);
        CHECK(p.heard->largest <= size);
        CHECK((p.heard->pieces > 1) == (p.heard->ended[0].size() > size));
        p.follow(size == 1 ? 3 : size == 2 ? 1 : size);
        CHECK(difference(*p.a, *p.b) == "");
        CHECK(ask(*p.b, "select count(*), sum(a), max(length(s)) from u") == ask(*p.a, "select count(*), sum(a), max(length(s)) from u"));
        CHECK(ask(*p.b, "select sum(n) from t") == "192");
    }
}

TEST_CASE("follower: transactions that end otherwise", "[sql][follower]")
{
    Pair p("create table t (id int primary key, s text); insert into t values (1, 'a')");
    p.heard->size = 16;
    // Rolled back: the pieces that were given are dropped.
    exec(*p.a, "begin; insert into t values (2, 'bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb'); create table u (a int); rollback");
    CHECK(p.heard->ended.empty());
    CHECK(p.heard->drops == 1);
    // One that nothing was given of ends without a word.
    p.heard->size = 1 << 20;
    exec(*p.a, "begin; insert into t values (2, 'b'); rollback");
    CHECK(p.heard->drops == 1);
    p.heard->size = 16;
    CHECK(error_of(*p.a, "insert into t values (3, 'cccccccccccccccccccccccc'), (1, 'd')").find("23505") != std::string::npos);
    CHECK(p.heard->ended.empty());
    CHECK(difference(*p.a, *p.b) == "");

    // Of a statement that failed under a savepoint what it wrote and took back is told.
    exec(*p.a, "begin; insert into t values (2, 'b'); savepoint p");
    (void)error_of(*p.a, "insert into t values (3, 'c'), (1, 'd')");
    exec(*p.a, "rollback to p; insert into t values (4, 'e'); commit");
    p.follow(5);
    CHECK(difference(*p.a, *p.b) == "");
    CHECK(ask(*p.b, "select id from t order by id") == "1; 2; 4");

    // On the follower: a transaction dropped before its end, and after it.
    exec(*p.a, "create table w (a int); insert into w values (1), (2)");
    const auto all = std::exchange(p.heard->ended, {});
    REQUIRE(all.size() == 2);
    {
        auto& f = *p.follower;
        REQUIRE(f.piece({all[0].data(), all[0].size() / 2}, false));
        f.drop();
        REQUIRE(f.piece(all[0], true));
        f.drop();
        CHECK(ask(*p.b, "select count(*) from pg_class where relname = 'w'") == "0");
        // Nobody sees it before the commit; then all sessions do.
        auto other = p.b->session();
        CHECK(ask(other, "select count(*) from pg_class where relname = 'w'") == "0");
        REQUIRE(f.piece(all[0], true));
        CHECK(ask(other, "select count(*) from pg_class where relname = 'w'") == "0");
        REQUIRE(f.commit());
        CHECK(ask(other, "select count(*) from pg_class where relname = 'w'") == "1");
        REQUIRE(f.piece(all[1], true));
        REQUIRE(f.commit());
        CHECK(ask(other, "select sum(a) from w") == "3");
        CHECK(ask(*p.b, "select sum(a) from w") == "3");
    }
    CHECK(difference(*p.a, *p.b) == "");
}

TEST_CASE("follower: a piece that nobody takes fails the transaction", "[sql][follower]")
{
    Pair p("create table t (id int primary key, s text)");
    p.heard->size = 32;
    int left = 1;
    p.heard->refuse = [&]() -> Expected<void> {
        if (left-- > 0) return {};
        return make_error(ErrorCode::IO, "no such luck");
    };
    CHECK(error_of(*p.a, "insert into t select i, 'text' from generate_series(1, 100) i").find("no such luck") != std::string::npos);
    CHECK(ask(*p.a, "select count(*) from t") == "0");
    // Under a savepoint the statement's error is taken back, but not what was lost.
    left = 0;
    exec(*p.a, "begin; savepoint s");
    CHECK(error_of(*p.a, "insert into t values (1, 'texttexttexttexttexttexttexttexttexttext')").find("no such luck") != std::string::npos);
    p.heard->refuse = nullptr;
    exec(*p.a, "rollback to s; insert into t values (2, 'x')");
    CHECK(error_of(*p.a, "commit").find("could not be told") != std::string::npos);
    CHECK(ask(*p.a, "select count(*) from t") == "0");
    CHECK(p.heard->ended.empty());
    exec(*p.a, "insert into t values (3, 'x')");
    p.follow();
    CHECK(difference(*p.a, *p.b) == "");
}

TEST_CASE("follower: a follower that becomes a leader goes on as the leader would", "[sql][follower]")
{
    Pair p("create type mood as enum ('sad', 'ok'); create table t (id serial primary key, m mood, s text, b text collate \"C\" unique);"
           "create table h (a int, s text); create index hs on h (s); create view v as select s, m from t");
    exec(*p.a, "insert into t (m, s, b) values ('ok', 'a', 'x'), ('sad', 'b', 'y')");
    exec(*p.a, "insert into h select i, repeat('z', 7 * i) from generate_series(1, 90) i; delete from h where a > 80");
    exec(*p.a, "create table gone (a int); drop table gone; alter type mood add value 'glad'; alter table t add column n int default 1");
    exec(*p.a, "begin; create sequence q; select setval('q', 40); create function f(int) returns int immutable language sql as 'select $1 + 1'; commit");
    exec(*p.a, "create index hf on h (f(a)); insert into h values (1000, 'f')");
    p.follow(100);
    REQUIRE(difference(*p.a, *p.b) == "");
    storage(*p.a).tell(nullptr);
    p.heard = nullptr;
    p.follower.reset();
    // The next numbers of rows, objects, containers, sequences and OIDs are the same.
    const char* const next[] = {
        "insert into t (m, s, b) values ('glad', 'c', 'z') returning id",
        "insert into h values (91, 'new'), (92, 'x'); create table big (s text); insert into big values (repeat('large', 10000)), ('small')",
        "create table n (a int primary key, b int unique, s text); insert into n values (1, 2, nextval('q'))",
        "alter table h add column c int default 3; update h set s = 'u' where a = 5",
        "create or replace view v as select s, m, id from t; comment on view v is 'v'",
        "alter table h rename to h3; create table h (a int); insert into h values (1)",
        "drop function f(int) cascade; drop table t cascade; create role follower_r; drop role follower_r",
    };
    for (const char* s: next) {
        exec(*p.a, s);
        exec(*p.b, s);
        CHECK(difference(*p.a, *p.b) == "");
    }
}

TEST_CASE("follower: incremental views go on with a new leader", "[sql][follower]")
{
    // The follower has the views' rows, and nothing of the circuit that keeps them.
    Pair p("create table t (id int primary key, g int, v int); create table n (g int primary key, name text);"
           "create materialized view s with (incremental = true) as select g, sum(v) as v, count(*) as c from t group by g;"
           "create materialized view j with (incremental = true) as select n.name, t.id from t left join n on n.g = t.g");
    const auto right = [](Database& db) {
        CHECK(ask(db, "select * from s order by g") == ask(db, "select g, sum(v), count(*) from t group by g order by g"));
        CHECK(ask(db, "select * from j order by id") == ask(db, "select n.name, t.id from t left join n on n.g = t.g order by t.id"));
    };
    // Its circuit from before, of a transaction of its own, is not used.
    p.follower.reset();
    exec(*p.b, "begin; insert into t values (1, 1, 1); rollback");
    storage(*p.b).tell(nullptr);    // with MEMORIA_SQL_MIRROR it has got a mirror, which would not hear of what the follower does
    p.follower.emplace(storage(*p.b));
    exec(*p.a, "insert into n values (1, 'one'), (2, 'two'); insert into t select i, i % 4, i * 3 from generate_series(1, 40) i");
    exec(*p.a, "delete from t where g = 3; update n set name = 'uno' where g = 1; begin; update t set v = v + 1 where id < 9; savepoint x;"
               "delete from t; rollback to x; commit");
    p.follow(64);
    CHECK(difference(*p.a, *p.b) == "");
    right(*p.b);
    CHECK(ask(*p.b, "select count(*) from s") == "3");
    // It keeps no circuit: the views' rows came as rows.
    CHECK(storage(*p.a).view_circuit());
    CHECK_FALSE(storage(*p.b).view_circuit());
    storage(*p.a).tell(nullptr);
    p.heard = nullptr;
    p.follower.reset();
    for (const char* s: {"insert into t values (100, 3, 5), (101, 1, 7)", "update n set g = 0 where g = 2", "delete from t where id = 4", "update t set g = g + 1"}) {
        exec(*p.a, s);
        exec(*p.b, s);
        right(*p.b);
        CHECK(ask(*p.a, "select * from s order by g") == ask(*p.b, "select * from s order by g"));
    }
}

TEST_CASE("follower: a damaged transaction changes nothing", "[sql][follower]")
{
    static const char* const setup =
        "create table t (id int primary key, s text); create table h (a int, s text); create index hs on h (s); create index hl on h (lower(s));"
        "create sequence q; insert into t values (1, 'a'), (2, 'b'); insert into h values (1, 'one'), (2, 'two')";
    Pair p(setup);
    exec(*p.a, "begin; insert into t values (3, 'c'); update t set s = 'bb' where id = 2; delete from t where id = 1;"
               "insert into h select i, 'n' || i from generate_series(3, 8) i; select nextval('q'); create table n (a int unique);"
               "insert into n values (1); update h set s = 'n' where a > 4; alter table h add column d int default 4; alter table h alter column d type text;"
               "alter table h drop column d; truncate h; insert into h values (9, 'NINE'); create index ha on h (a); drop table t; commit");
    REQUIRE(p.heard->ended.size() == 1);
    const Raw good = p.heard->ended[0];
    File same;
    std::filesystem::copy_file(p.fb.path, same.path);
    auto c = opened(same.path);

    size_t refused = 0;
    const auto attempt = [&](const Raw& bad) {
        p.follower.emplace(storage(*p.b));
        const auto r = p.follower->piece(bad, true);
        if (!r) {
            refused++;
            // Nothing else is taken either, until the database is made anew.
            CHECK_FALSE(p.follower->piece(good, true));
        }
        p.follower->drop();
        return bool(r);
    };
    // Cut at any byte.
    for (size_t n = 1; n < good.size(); n++) {
        INFO(n);
        const bool ok = attempt(Raw(good.begin(), good.begin() + ptrdiff_t(n)));
        // At a command's end it is a shorter transaction.
        if (ok) CHECK(p.follower->trace().size() < 4000);
    }
    CHECK(refused > good.size() / 2);
    CHECK(difference(*p.b, c) == "");
    // Any byte another one: it is refused, or is another transaction; the process goes on.
    refused = 0;
    for (size_t i = 0; i < good.size(); i++) {
        for (const uint8_t x: {uint8_t(0x01), uint8_t(0x80), uint8_t(0xFF)}) {
            INFO(i << " ^ " << int(x));
            Raw bad = good;
            bad[i] ^= x;
            (void)attempt(bad);
        }
    }
    CHECK(refused > good.size());
    CHECK(difference(*p.b, c) == "");
    p.follower.emplace(storage(*p.b));
    p.follow();
    CHECK(difference(*p.a, *p.b) == "");
}

TEST_CASE("follower: a database that is another one is found out", "[sql][follower]")
{
    const auto wrong = [](const std::string& on_b, const std::string& on_a) {
        Pair p("create table h (a int, s text); insert into h values (1, 'a'), (2, 'b'); create table k (id int primary key)");
        p.follower.reset();
        exec(*p.b, on_b);
        CHECK(difference(*p.a, *p.b) != "");
        p.follower.emplace(storage(*p.b));
        exec(*p.a, on_a);
        const auto r = p.follower->piece(p.heard->ended.at(0), true);
        std::string e = r ? "" : to_string(r.error());
        p.follower->drop();
        return e;
    };
    CHECK(wrong("insert into h values (3, 'c')", "insert into h values (9, 'z')").find("the next row of table \"h\" is 4, not 3") != std::string::npos);
    CHECK(wrong("insert into h values (3, 'c')", "insert into h select i, 'z' from generate_series(1, 5) i").find("is 4, not 3") != std::string::npos);
    CHECK(wrong("delete from h where a = 1", "update h set s = 'q' where a = 1").find("has no row 1") != std::string::npos);
    CHECK(wrong("delete from h where a = 1", "delete from h where a = 1").find("has no row 1") != std::string::npos);
    // What the transaction does not write differs: it is found by what the row was.
    const std::string other = "a row that the transaction changed or removed was another one here";
    CHECK(wrong("update h set s = 'q' where a = 1", "update h set a = 5 where a = 1").find(other) != std::string::npos);
    CHECK(wrong("update h set s = 'q' where a = 1", "delete from h where a = 1").find(other) != std::string::npos);
    CHECK(wrong("update h set s = null where a = 2", "alter table h add column c int default 1").find(other) != std::string::npos);
    CHECK(wrong("delete from h where a = 2", "alter table h add column c int default 1").find("has 1 rows, not 2") != std::string::npos);
    CHECK(wrong("insert into k values (4)", "alter table h add column c int default 1; insert into k values (5)").empty());
    CHECK(wrong("drop table h", "insert into h values (9, 'z')").find("no table of RID") != std::string::npos);
}

TEST_CASE("follower: what differs is named", "[sql][follower]")
{
    const auto differ = [](const std::string& on_b) {
        Pair p("create table h (a int, s text); create index hs on h (s); insert into h values (1, 'a'), (2, 'b');"
               "create table k (id int primary key, s text); insert into k values (1, 'k'); create sequence q");
        p.follower.reset();
        CHECK(difference(*p.a, *p.b) == "");
        exec(*p.b, on_b);
        const auto d = difference(*p.a, *p.b);
        CHECK(difference(*p.b, *p.a) != "");
        INFO(d);
        CHECK(d != "");
        return d;
    };
    CHECK(differ("create table n (a int)").find("only the second has") != std::string::npos);
    CHECK(differ("drop table k").find("only the first has") != std::string::npos);
    CHECK(differ("update h set a = 3 where a = 2").find("entry 1") != std::string::npos);
    CHECK(differ("update k set s = 'l'").find("entry 0") != std::string::npos);
    CHECK(differ("select nextval('q')") != "");
    // The next RID is a part of the contents.
    CHECK(differ("insert into h values (3, 'c'); delete from h where a = 3").find("the next RID") != std::string::npos);
    CHECK(differ("comment on table h is 'c'") != "");
}

TEST_CASE("follower: the outbox", "[sql][follower]")
{
    Pair p;
    auto& s = storage(*p.a);
    const Raw one{1, 2, 3}, two(5000, 9);
    exec(*p.a, "begin; create table t (a int)");
    REQUIRE(s.put_outbox(7, one));
    REQUIRE(s.put_outbox(8, two));
    exec(*p.a, "commit");
    p.follow(900);
    CHECK(difference(*p.a, *p.b) == "");
    exec(*p.a, "begin; insert into t values (1)");
    REQUIRE(s.forget_outbox(7));
    REQUIRE(s.put_outbox(9, one));
    exec(*p.a, "commit");
    CHECK(difference(*p.a, *p.b) != "");
    p.follow();
    CHECK(p.trace.find("drop values to 7") != std::string::npos);
    CHECK(difference(*p.a, *p.b) == "");
}

TEST_CASE("follower: computed keys are the leader's", "[sql][follower]")
{
    // The indexes' function depends on a setting that only the leader's session has.
    Pair p("create function g(text) returns text immutable language sql as $$ select $1 || coalesce(current_setting('my.s', true), '') $$;"
           "create table t (id int primary key, s text); insert into t values (1, 'one'), (2, 'two');"
           "create index tg on t (g(s)); create index tw on t using gin (to_tsvector('simple', g(s)));"
           "create materialized view v as select id, s from t; create index vg on v (g(s)); create index vw on v using gin (to_tsvector('simple', g(s)))");
    exec(*p.a, "set my.s = ' leader'");
    const auto same = [&](const std::string& text) {
        INFO(text);
        exec(*p.a, text);
        p.follow(300);
        CHECK(difference(*p.a, *p.b) == "");
    };
    same("insert into t values (3, 'three')");
    same("update t set s = 'zwei' where id = 2");
    same("delete from t where id = 3");
    // Rows of a statement appended together.
    same("refresh materialized view v");
    CHECK(p.trace.find("append rows 2 of") != std::string::npos);
    same("create index tg2 on t (g(s || s)); create index tw2 on t using gin (to_tsvector('simple', g(s || s)))");
    same("drop materialized view v; alter table t alter column s type varchar(400)");

    // Many keys do not wait for their statement's end.
    exec(*p.a, "insert into t select i, repeat('k', 90) || i from generate_series(100, 3000) i");
    p.follow();
    exec(*p.a, "create index big on t (g(s))");
    p.follow();
    size_t commands = 0;
    for (size_t at = 0; (at = p.trace.find("index keys", at)) != std::string::npos; at++) commands++;
    CHECK(commands > 3);
    CHECK(difference(*p.a, *p.b) == "");
}

TEST_CASE("follower: the recorder's last keys", "[sql][follower]")
{
    Pair p("create table t (a int)");
    Heard h;
    {
        storage_impl::Recorder r(h, storage(*p.a));
        REQUIRE(r.index_key(77, true, "ab"));
        REQUIRE(r.index_key(77, false, "c"));
        REQUIRE(r.end());
        r.committed();
    }
    REQUIRE(h.ended.size() == 1);
    CHECK(h.ended[0] == Raw{7, uint8_t(storage_impl::Command::index_keys), 77, 5, 'a', 'b', 2, 'c'});
}

TEST_CASE("follower: a dropped transaction leaves nothing to the next one", "[sql][follower]")
{
    // Two leaders of one database, one after the other: the first one's transaction was not confirmed.
    const std::string setup = "create table h (a int, s text); create index hs on h (s); create index ha on h (a); insert into h values (1, 'one')";
    for (const bool whole: {true, false}) {
        for (const std::string next: {"insert into h values (2, 'two')", "alter table h add column n int default 5", "comment on table h is 'c'"}) {
            INFO(whole << " " << next);
            Pair lost(setup), p(setup);
            exec(*lost.a, "begin; insert into h values (7, 'x'); drop index hs; alter table h drop column a; insert into h values ('y'); create table z (a int); commit");
            const Raw t = lost.heard->ended.at(0);
            REQUIRE(p.follower->piece(t, whole));
            CHECK(p.follower->trace().find("drop container") != std::string::npos);
            p.follower->drop();
            const auto version = storage(*p.b).catalog().version;
            exec(*p.a, next);
            p.follow();
            if (next.starts_with("insert")) CHECK(storage(*p.b).catalog().version == version);
            CHECK(difference(*p.a, *p.b) == "");
            exec(*p.a, "insert into h values (3, 'three')");
            p.follow();
            CHECK(difference(*p.a, *p.b) == "");
            // The next one after a commit.
            exec(*p.a, "drop index ha; alter table h drop column s");
            exec(*p.a, "insert into h (a) values (4)");
            p.follow();
            CHECK(difference(*p.a, *p.b) == "");
        }
    }
}

TEST_CASE("follower: its sessions read what is there now", "[sql][follower]")
{
    Pair p("create table h (a int, s text); insert into h values (1, 'one')");
    auto other = p.b->session();
    const std::string q = "select * from h";
    CHECK(ask(*p.b, q) == "1,one");
    CHECK(ask(other, q) == "1,one");
    auto held = p.b->prepare(q);
    REQUIRE(held);
    exec(*p.a, "alter table h add column c int default 3");
    p.follow();
    CHECK(ask(*p.b, q) == "1,one,3");
    CHECK(ask(other, q) == "1,one,3");
    REQUIRE(held->step());
    CHECK(held->column_count() == 3);
    held = std::unexpected(Error{});
    exec(*p.a, "alter table h drop column s");
    p.follow();
    CHECK(ask(*p.b, q) == "1,3");
    CHECK(ask(other, q) == "1,3");
}

// The follower reads again only what changed: the module's own function did not.
TEST_CASE("follower: a module goes with the library's texts that it has", "[sql][follower][reeve][kept]")
{
    Pair p("");
    DatalogLibrary library;
    library.names = {"words"};
    library.text = [](std::string_view name) { return name == "words" ? std::optional<std::string>("// Which.\n.comp Say<T>(on(x: T)) {\n    .decl say(x: T)\n    say(x) :- on(x).\n}\n") : std::nullopt; };
    p.a->set_library(std::move(library));
    exec(*p.a, "create module as $r$module m;\nactor a {\n  event go(n: int);\n  state log(n: int);\n  rules {\n    .use words\n    .decl gone(n: int)\n    gone(n) :- go(n).\n"
               "    .init w = words.Say<int>(gone)\n    +log(n) :- w.say(n).\n  }\n}\n$r$");
    p.follow();
    const std::string q = "select library, error from reeve_modules";
    CHECK(ask(*p.b, q) == "words,null");
    exec(*p.a, "drop function m.library()");
    p.follow();
    CHECK(ask(*p.b, q) == ask(*p.a, q));
    CHECK(ask(*p.b, q).contains("the library has no text 'words'"));
}

TEST_CASE("follower: a cluster's databases", "[sql][follower]")
{
    Pair p("create table t (a int)");
    File system;
    auto cluster = Database::open_cluster(system.path, [](const UUID&) { return false; });
    if (!cluster) FAIL(to_string(cluster.error()));
    REQUIRE(p.a->set_cluster(*cluster));
    // The mark is in the system database as it was between the two phases.
    File between;
    Database::set_two_phase_hook([&](int step) {
        if (step == 1) std::filesystem::copy_file(system.path, between.path);
    });
    exec(*p.a, "begin; create role follower_one; insert into t values (1); commit");
    Database::set_two_phase_hook({});
    UUID mark;
    REQUIRE(Database::open_cluster(between.path, [&](const UUID& m) { mark = m; return false; }));
    REQUIRE(p.heard->ended.size() == 1);
    p.follow();
    // It is the leader's own.
    CHECK(p.a->decided(mark));
    CHECK_FALSE(p.b->decided(mark));
    CHECK(difference(*p.a, *p.b) == "");

    // The system database is told of before either has committed.
    auto h = std::make_unique<Heard>();
    auto& roles = *h;
    storage(*cluster).tell(std::move(h));
    roles.refuse = []() -> Expected<void> { return make_error(ErrorCode::IO, "no such luck"); };
    CHECK(error_of(*p.a, "begin; create role follower_two; insert into t values (2); commit").find("no such luck") != std::string::npos);
    CHECK(ask(*p.a, "select count(*) from t") == "1");
    CHECK(p.heard->ended.empty());
    roles.refuse = nullptr;
    exec(*p.a, "begin; create role follower_two; insert into t values (2); commit");
    CHECK(roles.ended.size() == 1);
    p.follow();
    CHECK(difference(*p.a, *p.b) == "");
    storage(*cluster).tell(nullptr);
}

TEST_CASE("follower: a command that says what can't be", "[sql][follower]")
{
    using storage_impl::Command;
    Pair p("create table h (a int, s text); create index hs on h (s); create index hl on h (lower(s)); create sequence q;"
           "insert into h values (1, 'one'), (2, 'two')");
    const auto& c = storage(*p.a).catalog();
    const auto key = [&](const char* name) { return rel_key(*c.schema_oid("public"), name); };
    const uint64_t h = rid(*p.a, "h"), hl = c.index(key("hl"))->ctr, heap = c.table(key("h"))->ctr;
    exec(*p.a, "insert into h values (3, 'three')");
    // Its row, after the index's key, the length, the command, the table, no old row and the RID.
    const Raw& all = p.heard->ended.at(0);
    REQUIRE(all[1] == uint8_t(Command::index_keys));
    const Raw row(all.begin() + 1 + all[0] + 5, all.end());

    const auto body = [](Command what, std::initializer_list<uint64_t> numbers, const Raw& rest = {}) {
        Raw r{uint8_t(what)};
        for (uint64_t n: numbers) storage_impl::put_varint(r, n);
        r.insert(r.end(), rest.begin(), rest.end());
        Raw all;
        storage_impl::put_varint(all, r.size());
        all.insert(all.end(), r.begin(), r.end());
        return all;
    };
    const auto error = [&](const Raw& bytes) {
        p.follower.emplace(storage(*p.b));
        const auto r = p.follower->piece(bytes, true);
        p.follower->drop();
        return r ? std::string("taken") : to_string(r.error());
    };
    const auto damaged = [&](Command what, const Raw& bytes) {
        const std::string e = error(bytes);
        INFO(e);
        CHECK(e.find(std::format("a damaged command of another server: {}", storage_impl::command_name(what))) != std::string::npos);
    };
    const uint64_t temp = TempBase + 9;
    // The numbers below that have a sign are twice their value.
    CHECK(error(body(Command::put_row, {h, 1, 2, 2}, row)).find("lacks some of its commands") != std::string::npos);
    CHECK(error(body(Command::drop_rows, {h, 0})).find("lacks some of its commands") != std::string::npos);
    CHECK(error(body(Command::keep_rows, {h})).find("lacks some of its commands") != std::string::npos);
    CHECK(error(body(Command::check, {1, 0, 0, 0, 0, 0, 0, 0})).find("was another one here") != std::string::npos);
    damaged(Command::check, body(Command::check, {0, 0, 0, 0, 0, 0, 0}));
    damaged(Command::drop_rows, body(Command::drop_rows, {h}));
    damaged(Command::change_rows, body(Command::change_rows, {h, 1, 2, 0, 0}));
    damaged(Command::change_rows, body(Command::change_rows, {h, 2, 1, 0, 0, 0}));
    damaged(Command::change_rows, body(Command::change_rows, {h, 1, 1}));
    damaged(Command::change_rows, body(Command::change_rows, {h, 1, 1, 0, 0}));
    damaged(Command::change_rows, body(Command::change_rows, {h, 0, 0, 1, 5}));
    damaged(Command::rows_anew, body(Command::rows_anew, {h, 2, 2, 1, 2}));
    damaged(Command::values, body(Command::values, {1, 1}));
    const auto after = [&](const Raw& first, const Raw& then) {
        Raw both = first;
        both.insert(both.end(), then.begin(), then.end());
        return both;
    };
    const Raw keep = body(Command::keep_rows, {h});
    damaged(Command::keep_rows, after(keep, keep));
    damaged(Command::values, after(keep, body(Command::values, {1, 1})));
    damaged(Command::rows_anew, after(keep, body(Command::rows_anew, {h, 2, 1, 1})));
    damaged(Command::rows_anew, after(keep, body(Command::rows_anew, {h, 2, 2, 1, 3})));
    CHECK(error(after(keep, body(Command::rows_anew, {h, 5, 2, 1, 2}))).find("has 2 rows, not 5") != std::string::npos);
    const Raw some = after(keep, body(Command::rows_anew, {h, 2, 2, 1, 0}));
    CHECK(error(some).find("lacks some of its commands") != std::string::npos);
    damaged(Command::rows_anew, after(some, body(Command::rows_anew, {h, 2, 2, 1, 0})));
    damaged(Command::values, after(some, body(Command::values, {3, 1, 0})));
    damaged(Command::values, after(some, body(Command::values, {0, 1, 0})));
    damaged(Command::values, after(some, body(Command::values, {2, 2, 0})));
    damaged(Command::values, after(some, body(Command::values, {2, 1, 9, 0})));
    CHECK(error(body(Command::put_row, {h, 1, 2, 4}, row)).find("got the RID 1, not 2") != std::string::npos);
    REQUIRE(error(body(Command::objects, {1, h + 50, 0})) == "taken");
    damaged(Command::objects, body(Command::objects, {2, h + 50, 0, h + 50, 0}));
    damaged(Command::objects, body(Command::objects, {2, h + 51, 0, h + 50, 0}));
    damaged(Command::objects, body(Command::objects, {1, temp, 0}));
    damaged(Command::objects, body(Command::objects, {1, h + 50, 0, 1}));
    REQUIRE(error(body(Command::make_container, {90, 3})) == "taken");
    damaged(Command::make_container, body(Command::make_container, {temp, 3}));
    damaged(Command::make_container, body(Command::make_container, {90, 4}));
    REQUIRE(error(body(Command::drop_container, {hl})) == "taken");
    damaged(Command::drop_container, body(Command::drop_container, {temp}));
    damaged(Command::drop_container, body(Command::drop_container, {FirstCtr - 1}));
    // A container that the documents name and that is not there.
    const auto none = error(after(body(Command::drop_container, {heap}), body(Command::empty_table, {h})));
    INFO(none);
    CHECK(none.find("is not found") != std::string::npos);
    REQUIRE(error(body(Command::index_keys, {hl, 3, 'x'})) == "taken");
    damaged(Command::index_keys, body(Command::index_keys, {hl}));
    damaged(Command::index_keys, body(Command::index_keys, {hl, 1}));
    damaged(Command::index_keys, body(Command::index_keys, {temp, 3, 'x'}));
    REQUIRE(error(body(Command::skip_rids, {heap, 200})) == "taken");
    damaged(Command::skip_rids, body(Command::skip_rids, {heap, 0}));
    damaged(Command::skip_rids, body(Command::skip_rids, {heap, 1}));
    const uint64_t q = c.sequence(key("q"))->ctr;
    REQUIRE(error(body(Command::set_sequence, {q, 14, 1})) == "taken");
    damaged(Command::set_sequence, body(Command::set_sequence, {q, 14, 2}));
    REQUIRE(error(body(Command::fill_index, {h, c.index(key("hs"))->ctr})) == "taken");
    damaged(Command::fill_index, body(Command::fill_index, {h, hl}));
    // Rows with a gap: a heap's are one after another.
    const auto rows = [&](uint64_t step) {
        Raw r;
        for (const uint64_t s: {uint64_t(4), step}) {
            storage_impl::put_varint(r, s);
            storage_impl::put_varint(r, row.size());
            r.insert(r.end(), row.begin(), row.end());
        }
        return body(Command::append_rows, {h, 2}, r);
    };
    REQUIRE(error(rows(0)) == "taken");
    damaged(Command::append_rows, rows(2));
    CHECK(difference(*p.a, *p.b) != "");
    p.follower.emplace(storage(*p.b));
    p.follow();
    CHECK(difference(*p.a, *p.b) == "");
}

TEST_CASE("follower: rows are told by what changed", "[sql][follower]")
{
    Pair p("create table w (a int, b int, c text, d numeric, e text); create index wb on w (b);"
           "insert into w select i, i % 10, 'a rather long text of the row ' || i, i / 4.0, repeat('e', 100) from generate_series(1, 2000) i;"
           "create table k (id int primary key, x int, s text); insert into k select i, i, 's' || i from generate_series(1, 100) i;"
           "create table big (a int, s text); insert into big select i, repeat('large ' || i, 3000) from generate_series(1, 5) i");
    const auto w = rid(*p.a, "w"), k = rid(*p.a, "k"), big = rid(*p.a, "big");
    const auto bytes = [&](const std::string& text, std::string* trace = nullptr) {
        exec(*p.a, text);
        REQUIRE(p.heard->ended.size() == 1);
        const size_t n = p.heard->ended[0].size();
        p.follow();
        INFO(text);
        CHECK(difference(*p.a, *p.b) == "");
        if (trace) *trace = p.trace;
        return n;
    };
    std::string t;
    CHECK(bytes("update w set a = a + 1", &t) < 2000 * 19);
    CHECK(t == std::format("change rows 2000 of {}, columns 1; check", w));
    CHECK(bytes("update w set b = b + 1, d = d * 2 where a % 2 = 0", &t) > 0);
    CHECK(t.starts_with(std::format("change rows 1000 of {}, columns 2 4", w)));
    // A row in which fewer columns change goes with the others; one that stays as it is too.
    CHECK(bytes("update w set a = 7, b = case when a = 10 then b else 0 end where a between 9 and 11", &t) > 0);
    CHECK(t == std::format("change rows 3 of {}, columns 1 2; check", w));
    CHECK(bytes("update w set a = a where a = 20", &t) < 30);
    CHECK(t == std::format("change rows 1 of {}, columns; check", w));
    CHECK(bytes("delete from w where a > 100", &t) < 2100);
    CHECK(bytes("update k set x = null, s = s || '!' where id between 5 and 50", &t) > 0);
    CHECK(t == std::format("change rows 46 of {}, columns 2 3; check", k));
    // Two tables, a key that moves, the same row twice.
    CHECK(p.told("begin; update k set x = 1 where id = 7; update k set x = 2 where id = 7; delete from k where id = 8; update w set b = 3 where a = 30;"
                 "update k set id = 1000 where id = 9; commit") ==
          std::format("change rows 2 of {0}, columns 2; drop rows 1 of {0}; change rows 1 of {1}, columns 2; drop rows 1 of {0}; put row 1000 of {0}; check", k, w));
    // A large value that stays is not told; one that comes is.
    CHECK(bytes("update big set a = a + 1") < 200);
    CHECK(bytes("update big set s = s || '!' where a = 3", &t) > 10000);
    CHECK(t == std::format("change rows 1 of {}, columns 2; check", big));
    (void)p.told("begin; update w set a = 0 where a = 40; savepoint s; update w set a = 1, c = 'c' where a = 0; delete from w where a = 41; delete from k; rollback to s; commit");
    // Values that are equal and not the same.
    exec(*p.a, "create table n (a numeric, f double precision, c text)");
    p.follow();
    (void)p.told("insert into n values (1.0, 0, 'x'), (1.5, 1, 'y')");
    CHECK(p.told("update n set a = 1.00, f = '-0' where a = 1").find("columns 1 2") != std::string::npos);
    (void)p.told("update n set a = 12345678901234567890123456789012345678901234567890.5");
    (void)p.told("update n set a = a + 1, c = null");
}

TEST_CASE("follower: a table written anew", "[sql][follower]")
{
    Pair p("create type mood as enum ('sad', 'ok', 'happy'); create type pt as (x int, y int);"
           "create table h (a int, b int, s text, m mood, p pt); create index hb on h (b); create index hs on h (lower(s));"
           "insert into h select i, i % 7, 'row ' || i, (array['sad', 'ok', 'happy'])[1 + i % 3]::mood, row(i, i)::pt from generate_series(1, 3000) i;"
           "delete from h where a % 100 = 0; delete from h where a > 2950;"
           "create table k (id int primary key, u int unique, s text); insert into k select i, i, 's' || i from generate_series(-10, 100) i;"
           "create table e (a int);"
           "create table l (a int, s text); insert into l select i, repeat('large ' || i, 2000) from generate_series(1, 5) i;"
           "create table pa (a int, b int, s text) partition by range (a); create table pa1 partition of pa for values from (0) to (100);"
           "create table pa2 (s text, b int, a int); alter table pa attach partition pa2 for values from (100) to (200);"
           "create index pab on pa (b); insert into pa select i, -i, 'p' || i from generate_series(1, 199) i");
    const auto anew = [&](const std::string& text, size_t most, const std::string& has = "rows anew") {
        INFO(text);
        exec(*p.a, text);
        REQUIRE(p.heard->ended.size() == 1);
        const size_t n = p.heard->ended[0].size();
        p.follow();
        INFO(p.trace);
        CHECK(difference(*p.a, *p.b) == "");
        CHECK(p.trace.find(has) != std::string::npos);
        CHECK(p.trace.find("append rows") == std::string::npos);
        CHECK(p.trace.find("put row") == std::string::npos);
        INFO(n);
        CHECK(n < most);
    };
    const auto h = rid(*p.a, "h"), k = rid(*p.a, "k");
    // The index on lower(s) has its keys from the leader: 2,921 of some 20 bytes.
    const size_t keys = 100'000, docs = 12'000;
    anew("alter table h add column c int default 5", keys + docs, std::format("rows anew 2921 of {} from 1 2 3 4 5 0; values 1024; values 1024; values 873", h));
    anew("drop index hs", docs, "");
    anew("alter table h add column t text default 'a default that is the same for all rows'", docs);
    anew("alter table h add column r double precision default random()", docs + 2921 * 18);
    anew("alter table h alter column b type bigint", docs, std::format("rows anew 2921 of {} from 1 2 3 4 5 6 7 8; ", h));
    anew("alter table h alter column b type text using 'b' || b", docs + 2921 * 27, "from 1 0 3 4 5 6 7 8");
    anew("alter table h add column g int generated always as (a * 2) stored", docs + 2921 * 18);
    anew("alter table h drop column g", docs);
    anew("alter table h alter column a type numeric", docs + 2921 * 42);
    anew("alter type mood rename value 'ok' to 'fine'", docs + 2921 * 34);
    anew("alter type pt add attribute z int", docs + 2921 * 100);
    anew("alter table h drop column s", docs);
    anew("alter table h add constraint hu unique (a)", docs);
    anew("alter table h drop constraint hu", docs);
    // Clustered by its key, then not, then again: a heap's RIDs are new ones.
    anew("alter table k drop constraint k_pkey", docs, std::format("rows anew 111 of {} from 1 2 3", k));
    anew("alter table k add primary key (id)", docs, std::format("rows anew 111 of {} from 1 2 3", k));
    anew("alter table k add column z int default 1", docs);
    anew("alter table k drop column u", docs);
    anew("alter table l add column b boolean default true", docs);
    anew("alter table l drop column a", docs);
    anew("alter table pa add column d int default 3", docs * 4);
    anew("alter table pa alter column b type text", docs * 4 + 199 * 30);
    anew("alter table pa drop column s", docs * 4);
    CHECK(p.told("alter table e add column b int default random() * 10").find("keep rows") == std::string::npos);
    // In a transaction with other changes of the same rows, and undone.
    (void)p.told("begin; update h set a = 1 where a = 2; alter table h add column v int; alter table h alter column v set default 4; insert into h (a) values (7);"
                 "alter table h drop column r; alter table h alter column v type text; delete from h where a = 5; commit");
    (void)p.told("begin; create table f (a int, b int); insert into f values (1, 2), (3, 4); alter table f drop column a; alter table f drop column b; commit");
    (void)p.told("alter table f add column c int default 9");
    exec(*p.a, "begin; alter table h drop column v; rollback");
    CHECK(p.heard->ended.empty());
    (void)p.told("insert into h (a) values (8)");
}
