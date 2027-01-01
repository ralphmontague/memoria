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

// Actors of Reeve (docs/reeve-actors-design.md): the laws of one actor's body (S1, S3, S4, S5),
// what it does as a program sees it in the test's host, and what is refused with which words.

#include <memoria/deem/library.hpp>
#include <memoria/sql/database.hpp>
#include <memoria/sql/datalog.hpp>
#include <memoria/sql/errors.hpp>
#include <memoria/sql/value.hpp>

#include "../../dsl-engine/sql/lib/reeve/actor_body.hpp"
#include "../../dsl-engine/sql/lib/reeve/ast.hpp"
#include "../../dsl-engine/sql/lib/reeve/vm.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <format>
#include <deque>
#include <map>
#include <random>
#include <sstream>
#include <string>

#include <sys/resource.h>

namespace memoria::sql::session_impl {
Expected<std::unique_ptr<Bench>> make_bench(std::string_view setup);
}

using namespace memoria;
using namespace memoria::sql;

namespace {

Database memory()
{
    auto db = Database::open();
    REQUIRE(db);
    return std::move(*db);
}
void exec(Database& db, std::string_view text)
{
    auto r = db.exec(text);
    if (!r) FAIL(std::string(text) + ": " + sql_message(r.error()) + "\n" + sql_detail(r.error()) + "\n" + sql_hint(r.error()) + "\n" + sql_context(r.error()));
}
std::string rows(Database& db, std::string_view sql)
{
    auto st = db.prepare(sql);
    if (!st) FAIL(std::string(sql) + ": " + sql_message(st.error()));
    std::string out;
    while (true) {
        auto r = st->step();
        if (!r) FAIL(std::string(sql) + ": " + sql_message(r.error()) + "\n" + sql_hint(r.error()) + "\n" + sql_context(r.error()));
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
void module(Database& db, std::string_view text) { exec(db, "create or replace module as $reeve$" + std::string(text) + "$reeve$"); }
std::string refused(Database& db, std::string_view text)
{
    auto r = db.exec("create or replace module as $reeve$" + std::string(text) + "$reeve$");
    if (r) return "none";
    const auto hint = sql_hint(r.error());
    return sql_message(r.error()) + (hint.empty() ? "" : " (" + hint + ")");
}
// The tests of the module `m` that do not hold, with their messages.
std::string failed(Database& db)
{
    return rows(db, "select test, error->>'message', error->>'hint', error->>'where' from m.test() where not ok");
}
// The error of the one test whose body this is, in a module with these items.
std::string error_in(Database& db, std::string_view items, std::string_view body)
{
    module(db, std::string("module m;\n") + std::string(items) + "\ntest \"t\" {\n" + std::string(body) + "\n}\n");
    return rows(db, "select coalesce(error->>'message' || coalesce(' (' || (error->>'hint') || ')', ''), 'none') from m.test()");
}

class MapShelf: public circuit::Shelf {
public:
    std::map<int64_t, std::vector<uint8_t>> values;
    Expected<void> each(int64_t from, int64_t to, const std::function<Expected<bool>(int64_t, std::span<const uint8_t>)>& fn) override
    {
        for (auto it = values.lower_bound(from); it != values.end() && it->first < to; ++it) {
            LOGOS_TRY(const bool more, fn(it->first, it->second));
            if (!more) break;
        }
        return {};
    }
    Expected<void> put(int64_t number, std::span<const uint8_t> value) override
    {
        values[number].assign(value.begin(), value.end());
        return {};
    }
    Expected<void> drop(int64_t from, int64_t to) override
    {
        values.erase(values.lower_bound(from), values.lower_bound(to));
        return {};
    }
};

template <class T>
T must(Expected<T> r)
{
    if (!r) FAIL(sql_message(r.error()) + "\n" + sql_detail(r.error()) + "\n" + sql_hint(r.error()) + "\n" + sql_context(r.error()));
    return std::move(*r);
}
void must(Expected<void> r)
{
    if (!r) FAIL(sql_message(r.error()) + "\n" + sql_detail(r.error()) + "\n" + sql_hint(r.error()) + "\n" + sql_context(r.error()));
}

constexpr std::string_view Account = R"(
module m;
const period = interval("1 hour");
pub schema Note { who: text, tags: [text] }
pub actor account {
    pub event put(id: int, sum: numeric, note: Note?);
    pub event take(sum: numeric);
    pub event odd(n: int);
    pub event none();
    state items(id: int, sum: numeric, note: Note?);
    state total(sum: numeric);
    state log(n: bigint, what: text);
    timer tick(at: timestamptz, id: int);
    rules {
        +tick(t + $period, i) :- put(i, _, _), now(t).
        +log(1000 + i, "tick") :- tick(_, i).
        tell(cat("item ", to_string(i), " of ", to_string(s))) :- tick(_, i), items(i, s, _).
        -tell(_) :- none().
    }
    on new(first) { sql insert into total values ($first); }
    on put(id, sum, note) {
        sql insert into items values ($id, $sum, $note);
        sql update total set sum = sum + $sum;
        sql insert into log values (${next_id()}, 'put');
        reply(value(sql select sum from total));
    }
    on take(sum) {
        sql update total set sum = sum - $sum;
        if value(sql select sum from total) < 0 { reject("not enough"); }
    }
    on odd(n) {
        try { sql insert into log values (${next_id()}, 'odd'); do tell("odd"); if n % 2 == 1 { fail("odd", "odd"); } }
        catch e { sql insert into log values (${next_id()}, 'even'); }
    }
    do tell(what: text) retry 2 { log(what); }
    pub fn sum() { return value(sql select sum from total); }
}
)";

// A bench of a session, bodies on it.
struct Bodies {
    std::unique_ptr<Bench> outer;
    std::shared_ptr<const reeve::ActorKind> kind;
    std::shared_ptr<reeve::ActorBench> bench;
    int64_t now = 1'000'000'000'000;
    uint64_t number{};

    explicit Bodies(std::string_view text)
    {
        outer = must(session_impl::make_bench(""));
        in([&](Ctx& ctx) -> Expected<void> {
            auto parsed = reeve::parse_module(text);
            for (const auto& e: parsed.errors) UNSCOPED_INFO(std::format("{}: {} ({})", e.pos, e.what, e.hint));
            REQUIRE(parsed.module);
            reeve::Run run(ctx);
            LOGOS_TRY(kind, reeve::make_kind(run, reeve::compile(parsed.module, std::string(text)), 0));
            LOGOS_TRY(bench, reeve::make_bench(*ctx.session, kind));
            return {};
        });
    }
    template <class F>
    void in(F&& f) { must(outer->run(now, 0, {}, [&](Ctx& ctx, Storage&) { return f(ctx); })); }

    using Out = std::vector<actors::Message>;
    Expected<Out> take(reeve::ActorBody& b, std::string event, std::vector<reeve::Val> args)
    {
        LOGOS_TRY(const auto bytes, reeve::message(reeve::ToBody(reeve::EventMessage{b.self_id(), "m", std::move(event), 7, std::move(args)})));
        return give(b, bytes, false);
    }
    Expected<Out> give(reeve::ActorBody& b, std::span<const uint8_t> bytes, bool tick)
    {
        Out out;
        LOGOS_TRY_VOID(b.take({++number, now, tick, bytes}, out));
        const auto d = must(b.differs());
        CHECK(d == "");                                  // S4
        return out;
    }
};

reeve::Val num(std::string_view t) { TextPool pool; return reeve::scalar(must(parse_value(t, SqlType{TypeId::numeric}, pool)), SqlType{TypeId::numeric}); }
reeve::Val whole(int64_t i) { return reeve::Val::of_int(i); }

std::string all(const reeve::ActorBody& b)
{
    std::multiset<std::string> lines;
    const auto& m = b.machine();
    for (size_t r = 0; r < b.kind().relations.size(); r++) {
        if (b.kind().relations[r].is == reeve::Rel::event) continue;
        must(b.rows(r, [&](std::span<const Value> row) -> Expected<void> {
            std::string l = b.kind().relations[r].name() + ":";
            for (const auto& v: row) l += " " + std::string(format(v).value_or("null"));
            lines.insert(l);
            return {};
        }));
    }
    for (const size_t r: {b.kind().memo, b.kind().ledger}) {
        m.rows(r, [&](std::span<const flow::Word> row) {
            const auto& c = r == b.kind().ledger ? std::string(m.circuit().symbols().text(row[1])) : std::to_string(flow::int_of_word(row[1]));
            lines.insert(std::format("own {}: {} {}", r == b.kind().ledger ? 1 : 0, flow::int_of_word(row[0]), c));
        });
    }
    std::string s;
    for (const auto& l: lines) s += l + "\n";
    return s;
}
std::string all(const Bodies::Out& out)
{
    std::string s;
    for (const auto& m: out) s += std::string(m.bytes.begin(), m.bytes.end()) + "\n";
    return s;
}

}

TEST_CASE("reeve actors: a body's laws", "[reeve]")
{
    Bodies on(Account);
    MapShelf shelf;
    const std::string id = "00000000-0000-0001-0000-000000000001";
    auto a = std::make_unique<reeve::ActorBody>(on.bench, id);                  // written and opened again after each entry
    auto b = std::make_unique<reeve::ActorBody>(on.bench, id);                  // of the same entries, never written
    CHECK_FALSE(must(a->open(shelf)));
    must(b->begin());
    auto kept = [&] {
        must(a->write(shelf));
        a->done(true);
        a = std::make_unique<reeve::ActorBody>(on.bench, id);
        CHECK(must(a->open(shelf)));
        CHECK(must(a->differs()) == "");
        CHECK(a->wake() == b->wake());
        CHECK(all(*a) == all(*b));                                              // S5, S1
    };
    auto both = [&](const std::string& event, std::vector<reeve::Val> args) {
        INFO(event);
        const auto x = must(on.take(*a, event, args)), y = must(on.take(*b, event, args));
        CHECK(all(x) == all(y));
        kept();
        return all(x);
    };
    // S3: an entry refused leaves nothing.
    auto no = [&](const std::string& event, std::vector<reeve::Val> args) {
        INFO(event);
        const auto before = all(*b);
        const auto wake = b->wake();
        std::string why;
        for (auto* x: {a.get(), b.get()}) {
            auto r = on.take(*x, event, args);
            REQUIRE_FALSE(r);
            why = sql_message(r.error());
            CHECK(x->usable());
            CHECK(must(x->differs()) == "");
            CHECK(all(*x) == before);
            CHECK(x->wake() == wake);
        }
        return why;
    };
    auto ticks = [&] {
        REQUIRE(b->wake());
        on.now = *b->wake();
        const auto x = must(on.give(*a, {}, true)), y = must(on.give(*b, {}, true));
        CHECK(all(x) == all(y));
        kept();
        return all(x);
    };

    both("new", {num("10.50")});
    CHECK(all(*b) == "total: 10.5\n");
    both("put", {whole(1), num("2.50"), {}});
    on.now += 5'000'000;
    both("put", {whole(2), num("0"), must(reeve::from_json(R"({"who": "ann", "tags": ["x", "y"]})"))});
    CHECK(all(*b).contains("items: 1 2.5 null\n"));
    CHECK(all(*b).contains("items: 2 0 {\"who\": \"ann\", \"tags\": [\"x\", \"y\"]}\n"));
    CHECK(all(*b).contains("own 0: 1 2\n"));
    CHECK(no("take", {num("13.01")}) == "not enough");
    CHECK(no("put", {whole(3), num("1"), whole(3)}).contains("Note expected"));
    CHECK(no("put", {whole(3)}) == "the event `put` takes 3 arguments, 1 given");
    CHECK(no("pt", {}) == "the actor `m.account` has no event `pt`");
    both("take", {num("13")});
    // What a `try` took back leaves no message, no action and no number.
    both("odd", {whole(1)});
    CHECK(all(*b).contains("log: 3 even\n"));
    CHECK_FALSE(all(*b).contains("odd"));
    CHECK(both("odd", {whole(2)}).contains("tell"));
    CHECK(all(*b).contains("log: 4 odd\n"));
    // Timers, and the action that a rule orders.
    CHECK(ticks().contains("item 1 of 2.5"));
    CHECK(all(*b).contains("log: 1001 tick\n"));
    CHECK(ticks().contains("item 2"));
    // All of them cancelled by a rule.
    both("none", {});
    CHECK_FALSE(all(*b).contains("own 1:"));
    CHECK_FALSE(b->wake());

    // Another actor on the same bench has rows of its own.
    reeve::ActorBody c(on.bench, "00000000-0000-0002-0000-000000000002");
    must(c.begin());
    must(on.take(c, "new", {num("1")}));
    CHECK(all(c) == "total: 1\n");
    CHECK(must(b->differs()) == "");
    CHECK(must(reeve::show(must(b->ask("m", "", "sum", {}, on.now)))) == "0");
    CHECK(must(reeve::show(must(c.ask("m", "", "sum", {}, on.now)))) == "1");
}

// S1 where it is hardest: programs that take rows without saying which. One body is opened again and again, one is not, and others with the
// same rows come and go beside them.
TEST_CASE("reeve actors: a body that was opened again reads its rows in the same order", "[reeve]")
{
    Bodies on(R"(module m;
pub actor a {
    pub event put(id: int, w: text);
    pub event move(id: int, w: text);
    pub event pop();
    pub event list();
    pub event pairs();
    pub event undone(id: int);
    state s(id: int, w: text);
    state t(w: text, n: numeric);
    timer u(at: timestamptz, id: int);
    rules { +t(w, "1.5") :- put(_, w). -t(w, "1.5") :- move(_, w). }
    on put(id, w) { sql insert into s values ($id, $w); sql insert into u values (now() + interval '1 day' * ($id % 3), $id); }
    on move(id, w) { sql update s set w = $w where id % 7 = $id % 7; }
    on pop() { let x = row(sql select id, w from s limit 1); if x == null { reply("none"); return; } sql delete from s where id = $x.id and w = $x.w; reply("${x.id} ${x.w}"); }
    on list() { let r = value(sql select string_agg(id || w, ',') || (select string_agg(w || n, ',') from t) || (select string_agg(id::text, ',') from (select id from u order by at limit 5) y) from s); reply(r); }
    on pairs() { let r = value(sql select string_agg(s.id || t.w, ',') from s join t on s.w = t.w); reply(r); }
    on undone(id) { try { sql delete from s where id < $id; sql insert into s values (-1, 'x'); fail("no", "no"); } catch e { } }
    on u(at, id) { sql insert into s values (${id + 1000}, 'late'); }
}
)");
    const std::string id = "00000000-0000-0001-0000-000000000001";
    std::mt19937_64 random(GENERATE(1, 2, 3));
    MapShelf shelf;
    auto a = std::make_unique<reeve::ActorBody>(on.bench, id), b = std::make_unique<reeve::ActorBody>(on.bench, id);
    CHECK_FALSE(must(a->open(shelf)));
    must(b->begin());
    std::deque<std::unique_ptr<reeve::ActorBody>> others;
    for (int n = 0; n < 250; n++) {
        const auto k = random() % 20;
        const std::string w(1, char('a' + random() % 5));
        const auto i = int64_t(random() % 40);
        if (k == 0) {
            others.push_back(std::make_unique<reeve::ActorBody>(on.bench, std::format("00000000-0000-0002-0000-{:012}", n)));
            must(others.back()->begin());
            for (int64_t j = 0; j < 10; j++) must(on.take(*others.back(), "put", {whole(j), reeve::Val::of_text("a")}));
        }
        else if (k == 1 && others.size() > 1) others.pop_front();
        const std::string event = k < 9 ? "put" : k < 11 ? "move" : k < 14 ? "pop" : k < 16 ? "list" : k < 18 ? "pairs" : "undone";
        std::vector<reeve::Val> args;
        if (event == "put" || event == "move") args = {whole(i), reeve::Val::of_text(w)};
        else if (event == "undone") args = {whole(i)};
        INFO(n << ": " << event);
        REQUIRE(all(must(on.take(*a, event, args))) == all(must(on.take(*b, event, args))));
        if (n % 50 == 49) {
            on.now += 86'400'000'000;
            REQUIRE(all(must(on.give(*a, {}, true))) == all(must(on.give(*b, {}, true))));
        }
        if (random() % 4 == 0) {
            must(a->write(shelf));
            a->done(true);
            a = std::make_unique<reeve::ActorBody>(on.bench, id);
            CHECK(must(a->open(shelf)));
        }
        REQUIRE(all(*a) == all(*b));
    }
}

TEST_CASE("reeve actors: the actions' ledger", "[reeve]")
{
    Bodies on(R"(
module m;
actor a {
    event go(n: int);
    state ends(what: text, n: int, why: text);
    on go(n) { do often(n); do once_(n); do soon(n); }
    on often.failed(n, why) { sql insert into ends values ('often', $n, $why); }
    on once_.failed(n, why) { sql insert into ends values ('once failed', $n, $why); }
    on once_.unknown(n) { sql insert into ends values ('once unknown', $n, ''); }
    on soon.failed(n, why) { sql insert into ends values ('soon', $n, $why); }
    do often(n: int) retry 2 { }
    do once_(n: int) once { }
    do soon(n: int) retry 9 within "5 seconds" { }
}
)");
    reeve::ActorBody b(on.bench, "00000000-0000-0001-0000-000000000001");
    must(b.begin());
    auto tries = [&](const Bodies::Out& out) {
        std::vector<reeve::TryMessage> r;
        for (const auto& m: out) {
            auto f = must(reeve::read_from_body(m.bytes));
            if (auto* t = std::get_if<reeve::TryMessage>(&f)) r.push_back(std::move(*t));
        }
        return r;
    };
    auto ends = [&](const reeve::TryMessage& t, bool ok, bool sure) {
        const auto bytes = must(reeve::message(reeve::ToBody(reeve::EndedMessage{t.id, t.tries, ok, sure, "it broke"})));
        return tries(must(on.give(b, bytes, false)));
    };
    auto first = tries(must(on.take(b, "go", {whole(1)})));
    REQUIRE(first.size() == 3);
    CHECK(first[0].key == "00000000-0000-0001-0000-000000000001-1");
    // `retry 2`: three tries, a second and two seconds between them.
    const int64_t t0 = on.now;
    CHECK(ends(first[0], false, true).empty());
    CHECK(b.wake() == t0 + 1'000'000);
    CHECK(ends(first[0], false, true).empty());         // told twice: heard once
    CHECK(b.wake() == t0 + 1'000'000);
    on.now = *b.wake();
    auto second = tries(must(on.give(b, {}, true)));
    REQUIRE(second.size() == 1);
    CHECK(second[0].tries == 2);
    CHECK(second[0].key == first[0].key);
    ends(second[0], false, false);
    CHECK(b.wake() == on.now + 2'000'000);
    on.now = *b.wake();
    auto third = tries(must(on.give(b, {}, true)));
    REQUIRE(third.size() == 1);
    ends(third[0], false, true);
    CHECK(all(b).contains("ends: often 1 it broke\n"));
    // `once`: it is known not to have happened, or it is not known.
    ends(first[1], false, false);
    CHECK(all(b).contains("ends: once unknown 1 \n"));
    // `within`: the end of the time, the try under way told to stop.
    CHECK(b.wake() == t0 + 5'000'000);
    on.now = *b.wake();
    const auto out = must(on.give(b, {}, true));
    REQUIRE(out.size() == 1);
    CHECK(std::holds_alternative<reeve::CancelMessage>(must(reeve::read_from_body(out[0].bytes))));
    CHECK(all(b).contains("ends: soon 1 it did not end within 5 seconds\n"));
    CHECK_FALSE(b.wake());
    auto again = tries(must(on.take(b, "go", {whole(2)})));
    ends(again[1], false, true);
    CHECK(all(b).contains("ends: once failed 2 it broke\n"));
    ends(again[0], true, false);
    ends(again[2], true, false);
    CHECK_FALSE(b.wake());
    CHECK_FALSE(all(b).contains("own 1:"));
}

namespace {

std::vector<reeve::TryMessage> tries_of(const Bodies::Out& out)
{
    std::vector<reeve::TryMessage> r;
    for (const auto& m: out) {
        auto f = must(reeve::read_from_body(m.bytes));
        if (auto* t = std::get_if<reeve::TryMessage>(&f)) r.push_back(std::move(*t));
    }
    return r;
}
std::string lost_of(const Bodies::Out& out)
{
    std::string r;
    for (const auto& m: out) {
        const auto f = must(reeve::read_from_body(m.bytes));
        if (const auto* l = std::get_if<reeve::LostMessage>(&f)) r += std::format("{}({}): {}\n", l->event, l->args.empty() ? "" : must(reeve::show(l->args[0])), l->why);
    }
    return r;
}

// A body of another version of the actor that `was` is a body of.
struct Over {
    std::unique_ptr<reeve::ActorBody> body;
    Bodies::Out out;
    std::string error{"none"};
};
Over over(Bodies& to, reeve::ActorBody& was, int64_t now)
{
    Over r;
    const auto before = all(was);
    to.now = now;
    r.body = std::make_unique<reeve::ActorBody>(to.bench, was.self_id());
    if (auto went = r.body->follow(was, {++to.number, now, false, {}, false}, r.out); !went) {
        r.error = sql_message(went.error());
        if (const auto h = sql_hint(went.error()); !h.empty()) r.error += " (" + h + ")";
        CHECK(r.out.empty());
        r.body.reset();
    }
    else CHECK(must(r.body->differs()) == "");
    CHECK(all(was) == before);
    CHECK(must(was.differs()) == "");
    return r;
}

constexpr std::string_view Id = "00000000-0000-0001-0000-000000000001";

}

TEST_CASE("reeve actors: a version with the same actor in it changes nothing (S9)", "[reeve][versions]")
{
    // The last has more: a state, an event, and a schema of another name with a field that may be null.
    std::string more(Account);
    const auto put = [&](std::string_view what, std::string_view with) {
        REQUIRE(more.find(what) != std::string::npos);
        more.replace(more.find(what), what.size(), with);
    };
    put("state log(n: bigint, what: text);", "state log(n: bigint, what: text); state seen(n: bigint); event look();");
    put("pub schema Note { who: text, tags: [text] }", "pub schema Remark { tags: [text], who: text? }");
    put("event put(id: int, sum: numeric, note: Note?);", "event put(id: int, sum: numeric, note: Remark?);");
    put("state items(id: int, sum: numeric, note: Note?);", "state items(id: int, sum: numeric, note: Remark?);");
    put("+log(1000 + i, \"tick\") :- tick(_, i).", "+log(1000 + i, w) :- tick(_, i), w = \"tick\".\n        +seen(n) :- look(), log(n, _).");
    Bodies one(Account), two(Account), other(Account), wide(more);
    size_t went = 0, fired = 0, ordered = 0, reopened = 0;
    for (uint64_t seed = 1; seed <= 60; seed++) {
        INFO("seed " << seed);
        std::mt19937_64 random(seed);
        const auto dice = [&](uint64_t n) { return random() % n; };
        const bool grows = seed % 2;
        Bodies* on = &two;
        MapShelf shelf;
        int64_t now = 1'000'000'000'000;
        auto a = std::make_unique<reeve::ActorBody>(two.bench, std::string(Id));      // goes over now and then
        reeve::ActorBody b(one.bench, std::string(Id));
        CHECK_FALSE(must(a->open(shelf)));
        must(b.begin());
        std::vector<reeve::TryMessage> tries;
        const auto sorted = [](const Bodies::Out& x) {
            std::multiset<std::string> r;
            for (const auto& m: x) r.emplace(m.bytes.begin(), m.bytes.end());
            return r;
        };
        const auto cross = [&] {
            Bodies& to = grows ? wide : on == &two ? other : two;
            if (&to == on) return Bodies::Out{};
            auto r = over(to, *a, now);
            CHECK(r.error == "none");
            REQUIRE(r.body);
            a = std::move(r.body);
            on = &to;
            shelf.values.clear();
            must(a->write(shelf));
            a->done(true);
            went++;
            return std::move(r.out);
        };
        const auto same = [&](Bodies::Out x, const Bodies::Out& y) {
            CHECK(sorted(x) == sorted(y));
            CHECK(all(*a) == all(b));
            CHECK(a->wake() == b.wake());
            for (auto& t: tries_of(y)) tries.push_back(std::move(t));
            ordered += y.size();
        };
        const auto ticks = [&](Bodies::Out x) {
            on->now = one.now = now;
            if (a->wake() && *a->wake() <= now) std::ranges::move(must(on->give(*a, {}, true)), std::back_inserter(x));
            Bodies::Out y;
            if (b.wake() && *b.wake() <= now) y = must(one.give(b, {}, true));
            same(std::move(x), y);
        };
        const auto message = [&](const std::string& event, const std::vector<reeve::Val>& args) {
            on->now = one.now = now;
            auto x = on->take(*a, event, args), y = one.take(b, event, args);
            REQUIRE(bool(x) == bool(y));
            if (y) same(std::move(*x), *y);
        };
        message("new", {num("100")});
        for (int i = 0; i < 40; i++) {
            now += int64_t(dice(20)) * 60'000'000;
            if (dice(4) == 0 && b.wake()) now = std::max(now, *b.wake());
            fired += b.wake() && *b.wake() <= now;
            ticks(dice(3) == 0 ? cross() : Bodies::Out{});
            switch (dice(6)) {
                case 0: case 1: message("put", {whole(int64_t(dice(5))), num(std::to_string(dice(30))), dice(2) ? reeve::Val() : must(reeve::from_json(R"({"who": "ann", "tags": ["x"]})"))}); break;
                case 2: message("take", {num(std::to_string(dice(90)))}); break;
                case 3: message("odd", {whole(int64_t(dice(2)))}); break;
                case 4: if (dice(3) == 0) message("none", {}); break;
                default:
                    if (tries.empty()) break;
                    const auto t = tries[dice(tries.size())];
                    const auto bytes = must(reeve::message(reeve::ToBody(reeve::EndedMessage{t.id, t.tries, dice(3) == 0, true, "it broke"})));
                    on->now = one.now = now;
                    auto x = must(on->give(*a, bytes, false));
                    same(std::move(x), must(one.give(b, bytes, false)));
            }
            must(a->write(shelf));
            a->done(true);
            if (dice(5) == 0) {
                a = std::make_unique<reeve::ActorBody>(on->bench, std::string(Id));
                CHECK(must(a->open(shelf)));
                CHECK(all(*a) == all(b));
                reopened++;
            }
        }
    }
    INFO(went << " went over, " << fired << " ticks, " << ordered << " messages, " << reopened << " opened again");
    CHECK(went > 300);
    CHECK(fired > 300);
    CHECK(ordered > 300);
}

TEST_CASE("reeve actors: what does not fit, and `on upgrade`", "[reeve][versions]")
{
    const std::string head = "module m; schema Tag { n: int } ", old = head + R"(
pub actor a {
    event go(n: int); event act(n: int); event mark(n: int);
    state sums(who: text, n: int);
    state marks(n: int);
    state tags(t: Tag);
    timer due(at: timestamptz, n: int);
    on go(n) { sql insert into sums values ('x' || $n, $n); sql insert into due values (${now() + interval("1 minute")}, $n); }
    on mark(n) { sql insert into marks values ($n); sql insert into tags values (${@{n: $n}}); let k = next_id(); }
    on act(n) { do keep(n); do gone(n); do other(n); }
    do keep(n: int) retry 5 within "1 hour" { }
    do gone(n: int) retry 5 within "1 hour" { }
    do other(n: int) retry 5 { }
}
)";
    Bodies from(old);
    reeve::ActorBody b(from.bench, std::string(Id));
    must(b.begin());
    must(from.take(b, "go", {whole(1)}));
    must(from.take(b, "go", {whole(2)}));
    must(from.take(b, "mark", {whole(7)}));
    const std::string rest = "event go(n: int); event act(n: int); event mark(n: int); state marks(n: int); state tags(t: Tag); timer due(at: timestamptz, n: int); ";
    const auto goes = [&](const std::string& items, std::string_view schema = "schema Tag { n: int }") {
        INFO(items);
        Bodies to("module m; " + std::string(schema) + " pub actor a { " + items + " }");
        auto r = over(to, b, from.now);
        return r.error == "none" ? all(*r.body) : r.error;
    };
    const auto lost = [](std::string_view kind, std::string_view name) {
        return std::format("the {} `{}` of the actor's version has no place in the new one, and its rows would be lost (`on upgrade({}) {{ .. }}` gets them)", kind, name, name);
    };
    const std::string sums = "state sums(who: text, n: int); ";
    const std::string is = all(b);
    CHECK(is.contains("own 0: 1 1\n"));
    CHECK(goes(rest + sums) == is);
    // Gone, of other columns or types, something else by that name.
    CHECK(goes(rest) == lost("state", "sums"));
    CHECK(goes(rest + "state sums(who: text); ") == lost("state", "sums"));
    CHECK(goes(rest + "state sums(who: text, n: bigint); ") == lost("state", "sums"));
    CHECK(goes(rest + "state sums(who: text, n: int, m: int); ") == lost("state", "sums"));
    CHECK(goes(rest + "timer sums(at: timestamptz, who: text, n: int); ") == lost("state", "sums"));
    CHECK(goes("state marks(n: int); state tags(t: Tag); " + sums) == lost("timer", "due"));
    // A new column that may be null, one that now may be, another order.
    CHECK(goes(rest + "state sums(n: int?, more: text?, who: text); ").contains("sums: 1 null x1\nsums: 2 null x2\n"));
    // A state that has no rows is not lost, whatever it was.
    {
        reeve::ActorBody none(from.bench, "00000000-0000-0002-0000-000000000002");
        must(none.begin());
        Bodies to("module m; actor a { event go(n: int); }");
        CHECK(over(to, none, from.now).error == "none");
    }
    // A schema is what its fields are.
    const std::string all_of = rest + sums;
    CHECK(goes(all_of, "schema Tag { n: int, m: text? }") == is);
    CHECK(goes(all_of, "schema Tag { n: int? }") == is);
    CHECK(goes(all_of, "schema Tag { .. }") == is);
    CHECK(goes(all_of, "schema Tag { n: int, m: text }") == lost("state", "tags"));
    CHECK(goes(all_of, "schema Tag { n: text }") == lost("state", "tags"));
    CHECK(goes(all_of, "schema Tag { m: int? }") == lost("state", "tags"));
    // The handler has the rows of what does not fit, and null for what does.
    const std::string by_hand = rest + R"(
        state total(who: text, n: bigint); state said(what: text); event news(n: int);
        rules { do_not(n) :- +total(_, n). -marks(n) :- total("x1", _), marks(n). }
        do do_not(n: bigint) once { }
        do tell(n: int) once { }
        on upgrade(sums, marks, never) {
            for r in sums { sql insert into total values (${r.who}, ${r.n} * 10); }
            sql insert into said values (${"${len(sums)} ${marks == null} ${never == null} ${next_id()}"});
            try { sql insert into said values ('no'); do tell(3); fail("x", "y"); } catch e { }
            do tell(len(sums));
            send self.news(5);
        } )";
    {
        Bodies to("module m; schema Tag { n: int } pub actor a { " + by_hand + " }");
        auto r = over(to, b, from.now);
        REQUIRE(r.error == "none");
        const auto now = all(*r.body);
        INFO(now);
        CHECK(now.contains("total: x1 10\ntotal: x2 20\n"));
        CHECK(now.contains("said: 2 true true 2\n"));
        CHECK(now.contains("own 0: 1 2\n"));
        CHECK_FALSE(now.contains("marks:"));                    // a wish of the rules is done
        CHECK_FALSE(now.contains("no\n"));
        const auto t = tries_of(r.out);                         // the rule has no news of the rows
        REQUIRE(t.size() == 1);
        CHECK(t[0].action == "tell");
        CHECK(must(reeve::show(t[0].args[0])) == "2");
        CHECK(r.out.size() == 2);                               // and the message
        // Kept, and opened again.
        MapShelf shelf;
        must(r.body->write(shelf));
        r.body->done(true);
        reeve::ActorBody again(to.bench, std::string(Id));
        CHECK(must(again.open(shelf)));
        CHECK(all(again) == now);
        CHECK(again.wake() == r.body->wake());
        // A timer that was due when it went over fires in the same step, and once.
        to.now = *b.wake();
        auto late = over(to, b, *b.wake());
        REQUIRE(late.body);
        CHECK_FALSE(late.body->wake());
        CHECK_FALSE(all(*late.body).contains("due:"));
    }
    // An error of the handler leaves the actor as it was: over() looks.
    CHECK(goes(rest + "state total(n: int); on upgrade(sums) { sql insert into total values (1); do_it(); } fn do_it() { fail(\"bad\", \"no such luck\"); }") == "no such luck");
    CHECK(goes(rest + "on upgrade(sums) { reject(\"not now\"); }") == "not now");
    must(from.take(b, "go", {whole(3)}));

    // Actions: those that the new version has go on, and a try of the others is the last.
    const auto tries = tries_of(must(from.take(b, "act", {whole(4)})));
    REQUIRE(tries.size() == 3);
    const auto end = [](Bodies& on, reeve::ActorBody& of, const reeve::TryMessage& t, bool ok) {
        return must(on.give(of, must(reeve::message(reeve::ToBody(reeve::EndedMessage{t.id, t.tries, ok, true, "it broke"}))), false));
    };
    const int64_t begun = from.now;
    end(from, b, tries[2], false);                              // `other` waits for another try
    const std::string less = rest + sums + "do keep(n: int) retry 5 within \"30 minutes\" { } do gone(m: int) retry 5 within \"1 hour\" { } ";
    Bodies to("module m; schema Tag { n: int } pub actor a { " + less + " }");
    auto r = over(to, b, from.now);
    REQUIRE(r.body);
    CHECK(lost_of(r.out) == "other(4): it broke; the new version of the module has no such action, and there is no other try\n");
    CHECK(tries_of(r.out).empty());
    CHECK(r.body->asks());
    MapShelf shelf;
    must(r.body->write(shelf));
    r.body->done(true);
    const auto copy = [&] {
        auto x = std::make_unique<reeve::ActorBody>(to.bench, std::string(Id));
        CHECK(must(x->open(shelf)));
        CHECK(all(*x) == all(*r.body));
        return x;
    };
    {
        auto x = copy();
        CHECK(lost_of(end(to, *x, tries[1], false)) == "gone(4): it broke\n");
        CHECK(lost_of(end(to, *x, tries[1], false)) == "");
        CHECK(end(to, *x, tries[0], false).empty());            // it has tries left
        CHECK(x->wake() == begun + 1'000'000);
    }
    {
        auto x = copy();
        CHECK(end(to, *x, tries[1], true).empty());
        CHECK(end(to, *x, tries[0], true).empty());
        CHECK_FALSE(x->asks());
        CHECK_FALSE(all(*x).contains("own 1:"));
    }
    {
        auto x = copy();                                        // the ends that `within` gives: the new one's, and that of the former
        to.now = begun + 30 * 60'000'000LL;
        const auto out = must(to.give(*x, {}, true));
        CHECK(out.size() == 1);
        CHECK(lost_of(out) == "");
        CHECK(x->asks());
        to.now = begun + 60 * 60'000'000LL;
        CHECK(lost_of(must(to.give(*x, {}, true))) == "gone(4): it did not end in its time\n");
        CHECK_FALSE(x->asks());
    }
    {
        auto x = copy();                                        // and one more version
        Bodies third(old);
        auto y = over(third, *x, begun);
        REQUIRE(y.body);
        CHECK(y.out.empty());
        CHECK(lost_of(end(third, *y.body, tries[1], false)) == "gone(4): it broke\n");
    }
}

TEST_CASE("reeve actors: a test of `on upgrade`", "[reeve][versions]")
{
    auto db = memory();
    module(db, R"(
module m;
pub actor account {
    pub event put(amount: numeric);
    pub state total(cents: bigint);
    state log(what: text);
    rules { shout(n) :- +total(n). }
    do shout(n: bigint) once { fail("never", "never"); }
    on put(amount) { sql update total set cents = cents + ($amount * 100)::bigint; }
    on upgrade(balance, notes) {
        for b in balance { sql insert into total values (($b.amount * 100)::bigint); }
        if notes != null { for n in notes { sql insert into log values (${n.what}); } }
    }
    pub fn log_of() { return rows(sql select what from log order by what); }
}
test "from amounts to cents" {
    let a = account.upgraded(@{balance: @[@{amount: 10.5}]});
    assert(value(sql select cents from m.account_total where actor = $a) == 1050);
    call a.put(1);
    assert(value(sql select cents from m.account_total) == 1150);
    assert(len(ask a.log_of()) == 0);
    let b = account.upgraded(@{balance: @[], notes: sql select 'n' || x as what from generate_series(1, 2) x});
    assert(len(ask b.log_of()) == 2);
}
)");
    CHECK(failed(db) == "");
    constexpr std::string_view with = "actor a { event go(); state s(n: int); on upgrade(old, older) { for r in old { sql insert into s values (${r.n}); } } } actor b { state s(n: int); }";
    const auto test = [&](std::string_view body) { return error_in(db, with, body); };
    CHECK(test("a.upgraded(@{old: @[@{n: 1}]});") == "none");
    CHECK(test("a.upgraded(@{oldr: @[@{n: 1}]});") == "`on upgrade` of `a` does not name `oldr` (is `old` meant?)");
    CHECK(test("a.upgraded(@{s: @[@{n: 1}]});") == "`on upgrade` of `a` does not name `s` (what it does not name comes over as it is, or is lost)");
    CHECK(test("a.upgraded(1);").starts_with("`upgraded` takes a document, and here is an int (`a.upgraded(@{state: @[@{column: value}]})`"));
    CHECK(test("a.upgraded(@{old: 1});").starts_with("`old`: a list of documents is wanted, and here is an int"));
    CHECK(test("a.upgraded(@{old: @[1]});").starts_with("`old`: a list of documents is wanted, and in it is an int"));
    CHECK(test("a.upgraded(@{});").starts_with("`upgraded` was given no state"));
    const auto no = [&](std::string_view items) { return refused(db, "module n; " + std::string(items)); };
    CHECK(no("actor b { state s(n: int); } test \"t\" { b.upgraded(@{s: @[]}); }").contains("the actor `b` has no `on upgrade` (without one, all that it had comes over as it is)"));
    CHECK(no("actor b { state s(n: int); on upgrade(o) { } } fn f() { b.upgraded(@{o: @[]}); }").contains("`upgraded` belongs to a test: it makes an actor that had an older version"));
    CHECK(no("actor b { state s(n: int); on upgrade() { } }").contains("`on upgrade` names the former states that this version has no place for"));
    CHECK(no("actor b { state s(n: int); on upgrade(o: any) { } }").contains("`o` is a former state: a list of documents, whose type is of no use here (write `on upgrade(o)`)"));
    CHECK(no("actor b { event upgrade(n: int); }").contains("`upgrade` is a name of the language's own (`on upgrade(..) { .. }` is there without an event)"));
    CHECK(no("actor b { state new(n: int); }").contains("`new` is a name of the language's own"));
}

TEST_CASE("reeve actors: messages, answers, time, actions in a test", "[reeve]")
{
    auto db = memory();
    exec(db, "create table done (id int, what text)");
    module(db, R"(
module m;
use service bank;
pub actor buyer {
    pub event buy(id: int, sum: numeric);
    event paid(id: int);
    pub state orders(id: int, state: text);
    pub state friends(who: actor);
    timer late(at: timestamptz, id: int);
    on new(friend) { if friend != null { sql insert into friends values ($friend); } }
    on buy(id, sum) {
        if exists(sql select 1 from orders where id = $id) { reject("again ${id}"); }
        sql insert into orders values ($id, 'new');
        sql insert into late values (${now() + interval("1 day")}, $id);
        do pay(id, sum);
        reply(@{id: $id, all: ${count(sql select * from orders)}});
    }
    on paid(id) {
        sql update orders set state = 'paid' where id = $id;
        for f in sql select who from friends { send f.who.buy(id + 100, 0); }
    }
    on late(at, id) { sql update orders set state = 'late' where id = $id and state <> 'paid'; }
    on pay.failed(id, sum, why) { sql update orders set state = $why where id = $id; }
    do pay(id: int, sum: numeric) retry 1 {
        sql insert into done values ($id, 'began');
        if sum > 0 { bank.pay(@{key: $action.id, sum: $sum}); }
        sql insert into done values ($id, 'paid');
        send self.paid(id);
    }
    pub fn state_of(id: int) { return value(sql select state from orders where id = $id); }
}
pub task buy(b: actor, id: int, sum: numeric) { let r = call b.buy(id, sum); return r.all; }

test "two of them" {
    let keys = @[];
    stub bank { fn pay(m) { keys.push(m.key); return @{ok: true}; } }
    let a = buyer.new(null);
    let b = buyer.new(a);
    assert(buy(b, 1, 5) == 1);
    let e = error_of(fn() { call b.buy(1, 5); });
    assert(e.kind == "rejected" and e.message == "again 1", e);
    send b.buy(1, 7);                          // refused, and nobody is told
    assert(ask b.state_of(1) == "new");
    pass(interval("0 seconds"));
    assert(ask b.state_of(1) == "paid" and ask a.state_of(101) == "paid");
    assert(len(keys) == 1 and keys[0] == "${b}-1", keys);
    let seen = rows(sql select actor, id, state from m.buyer_orders order by id);
    assert(seen == @[@{actor: $b, id: 1, state: "paid"}, @{actor: $a, id: 101, state: "paid"}], seen);
    assert(value(sql select count(*) from m.buyer_orders where actor = $a) == 1);
    let t = now();
    pass(interval("2 days"));
    assert(now() == t + interval("2 days"));
    assert(ask b.state_of(1) == "paid");
    assert(count(sql select * from done) == 4);
}
test "an action that fails" {
    let n = 0;
    stub bank { fn pay(m) { n = n + 1; fail("bank", "closed"); } }
    let a = buyer.new(null);
    send a.buy(1, 5);
    pass("0 seconds");
    assert(n == 1, n);
    let s = ask a.state_of(1);
    assert(s == "new", s);
    pass("1 hour");
    assert(n == 2 and ask a.state_of(1) == "closed");
    assert(value(sql select count(*) from done where what = 'paid') == 0);
    assert(value(sql select count(*) from done) == 2);      // a statement of an action is a transaction
}
test "a message of a try that was undone" {
    let a = buyer.new(null);
    try { send a.buy(1, 0); fail("x", "y"); } catch e { }
    pass("0 seconds");
    assert(count(sql select * from m.buyer_orders) == 0);
}
)");
    CHECK(failed(db) == "");
    CHECK(rows(db, "select count(*) from done") == "0");
}

TEST_CASE("reeve actors: states are sets, handlers' SQL", "[reeve]")
{
    auto db = memory();
    module(db, R"(
module m;
actor a {
    event put(n: numeric, l: [int], d: date?);
    event merge(n: numeric);
    event clear();
    event many(n: int);
    event few();
    event fresh();
    state s(n: numeric, l: [int], d: date?);
    state twice(n: numeric);
    rules { +twice(n) :- +s(n, _, _). -twice(n) :- clear(), twice(n). }
    on put(n, l, d) { sql insert into s values ($n, $l, $d); }
    on many(n) { sql insert into s select g % 3, array[1, g % 2], null from generate_series(1, $n) g; }
    on few() { sql insert into s values (1, array[1], null), (2, array[1], null), (3, array[1], null); }
    on fresh() { sql insert into s values (3, array[1], null), (4, array[1], null), (5, array[1], null) on conflict do nothing; }
    on merge(n) { sql update s set n = $n; }
    on clear() { sql delete from s; }
    fn all() { return sql select n, l, d from s order by n, l; }
    fn twos() { return sql select n from twice order by n; }
}
test "sets" {
    let x = a.new();
    call x.put(1.50, @[1, 2], null);
    call x.put(1.5, @[1, 2], null);
    assert(ask x.all() == @[@{n: 1.5, l: @[1, 2], d: null}]);
    call x.put(1.5, @[1, 2], "2026-12-27" as date);
    assert(len(ask x.all()) == 2);
    call x.merge(7);
    assert(len(ask x.all()) == 2);
    call x.put(8, @[1, 2], null);
    call x.merge(9.00);
    assert("${(ask x.all())[0].n}" == "9" and len(ask x.all()) == 2);
    call x.clear();
    assert(len(ask x.all()) == 0);
    call x.many(60);
    assert(len(ask x.all()) == 6);
    assert(ask x.twos() == @[@{n: 0}, @{n: 1}, @{n: 2}], ask x.twos());
    call x.clear();
    call x.few();
    assert(len(ask x.all()) == 3);
    call x.fresh();
    call x.few();
    assert(len(ask x.all()) == 5, ask x.all());
}
)");
    CHECK(failed(db) == "");
}

TEST_CASE("reeve actors: what is refused, and how it is told", "[reeve]")
{
    auto db = memory();
    constexpr std::string_view a = "pub actor a { pub event go(n: int); event own(n: int); state s(n: int); on go(n) { %; } on own(n) { } fn f() { sql insert into s values (1); return 1; } }";
    auto items = [&](std::string_view body) { std::string r(a); return r.replace(r.find('%'), 1, body); };
    auto step = [&](std::string_view body) { return error_in(db, items(body), "let x = a.new(); call x.go(1);"); };
    CHECK(step("sql insert into s values ($n)") == "none");
    CHECK(refused(db, "module m; " + items("sql create table t (a int)")).contains("a step changes the actor's states and timers and defines nothing (an action, `do name(..);`"));
    CHECK(refused(db, "module m; " + items("a.new()")).contains("a step does not make actors yet"));
    CHECK(refused(db, "module m; " + items("self.f()")).contains("`self` is an actor, and gets messages (a function of the actor is called by its name: `f(..)`)"));
    CHECK(error_in(db, "fn made() { sql create table t (a int); }\n" + items("made()"), "let x = a.new(); call x.go(1);").starts_with("a statement that defines something is not known in an actor's step"));
    CHECK(step("sql insert into t values (1)") == "relation \"t\" does not exist (in a step names are the actor's own states and timers; an action reads and writes the database's tables)");
    CHECK(step("sql insert into s values (1); fail(\"no\", \"because\")") == "because");
    CHECK(step("reply(1); reply(2)") == "the step has given its reply already");
    CHECK(step("sql insert into s select null") .starts_with("null value in column"));
    auto test = [&](std::string_view body) { return error_in(db, items("reply(n)"), body); };
    CHECK(test("let x = a.new(); assert(call x.go(3) == 3);") == "none");
    CHECK(test("let x = a.new(1);").starts_with("`a.new` takes no argument, 1 given"));
    CHECK(test("let x = a.new(); call x.goo(1);") == "the actor `m.a` has no event `goo` (is `go` meant?)");
    CHECK(test("let x = a.new(); call x.go(\"x\");").starts_with("n: a text (\"x\"), int expected"));
    CHECK(test("let x = a.new(); ask x.f();") == "`ask` only reads (`send` or `call` an event of the actor: its handler writes)");
    CHECK(test("let x = a.new(); ask x.g();").starts_with("the actor `m.a` has no function `g`"));
    CHECK(test("let z = \"00000000-0000-0001-0000-000000000009\" as uuid; send z.go(1);").starts_with("there is no such actor"));
    CHECK(test("let z = 1; send z.go(1);").starts_with("a message goes to an actor, and here is an int"));
    // From another module what is not `pub` is closed.
    module(db, "module m; " + items("reply(n)") + " pub fn make() { return a.new(); }");
    module(db, "module m2; use m; test \"t\" { let x = m.make(); call x.go(1); call x.own(1); }");
    CHECK(rows(db, "select error->>'message' from m2.test()") == "the event `own` of `m.a` is closed");
    // Outside of tests nothing runs yet.
    exec(db, "create or replace module as $$ module m3; pub actor a { pub state s(n: int); } pub fn f() { return a.new(); } $$");
    for (const std::string_view q: {"select m3.f()", "select * from m3.a_s"}) {
        auto r = db.exec(q);
        REQUIRE_FALSE(r);
        CHECK(sql_message(r.error()) == "this database has no actors: they run in msqld, on the main branch of a database in a file");
    }
    // Rules are read with the module.
    auto rules = [&](std::string_view r) { return refused(db, "module r; const month = interval(\"1 month\");\nactor a { event e(n: int, d: any); event h(n: int); state s(n: int, d: any); on h(n) { }\nrules {\n" + std::string(r) + "\n} do act(n: int) once { } }"); };
    CHECK(rules("+s(n, d) :- e(n, d).") == "none");
    CHECK(rules("+s(n, d) :- e(n, d), x(n).").starts_with("line 4:"));
    CHECK(rules("+s(n, d) :- e(n, d), d < d.").starts_with("line 4:"));
    CHECK(rules("h(n) :- e(n, _).") == "line 4:1: rules: `h` is an event and is not derived");
    CHECK(rules("+s(n + $month, d) :- e(n, d).").contains("a month is of no certain length"));
    CHECK(rules("reply(n) :- e(n, _).").contains("`reply` belongs to a handler"));
}

TEST_CASE("reeve actors: what a step may not ask", "[reeve]")
{
    auto db = memory();
    const auto in = [&](std::string_view body) { return refused(db, std::format("module m;\npub actor a {{ pub event e(x: any); pub state s(id: int); on e(x) {{ {} }} }}", body)); };
    CHECK(in("sql insert into s select random();").contains("`random()` is not known in an actor's step: a replay would go another way (use `next_id()`, or an action)"));
    CHECK(in("let u = value(sql select pg_catalog.gen_random_uuid());").contains("`gen_random_uuid()` is not known"));
    CHECK(in("let u = value(sql select set_config('reeve.actor', '2', false));").contains("`set_config()` is not known in an actor's step (a step changes the actor's states"));
    CHECK(in("let u = value(sql select reeve_try('1'));").contains("`reeve_try()` is not known"));
    CHECK(in("sql insert into s values (1) -- random()\n;") == "none");
    // An action is no step.
    CHECK(refused(db, "module m; pub actor a { pub event e(); on e() { do f(); } do f() once { let x = value(sql select random()); } }") == "none");
    // A text that is made while it runs, and the tables themselves.
    CHECK(error_in(db, R"(pub actor a { pub event e(q: text); state s(id: int); on e(q) { reply(value(sql_text(q))); } })", R"x(
        let x = a.new();
        assert("${call x.e("select 1")}" == "1", "a query");
        let no = fn(q) { return error_of(fn() { call x.e(q); }).message; };
        assert(no("select random()") == "`random()` is not known in an actor's step: a replay would go another way", no("select random()"));
        assert(no("select count(*) from pg_sleep(1)") == "`pg_sleep()` is not known in an actor's step", no("select count(*) from pg_sleep(1)"));
        assert(no("select count(*) from reeve_own.s") == "`reeve_own` is not known in an actor's step", no("select count(*) from reeve_own.s"));
        assert(no("insert into reeve_own.s values (1) returning id") == "`reeve_own` is not known in an actor's step", "insert");
        assert(no("select (select count(*) from \"reeve_own\".s)") == "`reeve_own` is not known in an actor's step", "in a subquery");
        assert(no("select count(*) from reeve_state('m.a.s') as x(actor uuid)") == "`reeve_state()` is not known in an actor's step", "reeve_state");
)x") == "none");
    // A value that is no document, and a row that cannot be looked for.
    CHECK(error_in(db, R"(pub actor a { pub event e(x: any); pub event f(x: any); pub event g(t: text); state s(x: any); state l(t: text);
        on e(x) { sql insert into s values ($x); } on f(x) { sql insert into s values (to_jsonb($x)); } on g(t) { sql insert into l values ($t); } })", R"x(
        let a = a.new();
        let no = error_of(fn() { call a.e(5); });
        assert(no.hint == "a value of any kind is made a document by `to_jsonb($x)`", "${no}");
        for x in @[5, "t", true, 1.5, @{a: 1}, @[1]] { call a.f(x); }
        call a.g(repeat("abc", 500));
        let long = error_of(fn() { call a.g(value(sql select string_agg(md5(i::text), '') from generate_series(1, 200) i)); });
        assert(long.message == "a row of a state or a timer has a first column that is too long to be looked for", "${long}");
)x") == "none");
}

TEST_CASE("reeve actors: a step without an end", "[reeve]")
{
    auto db = memory();
    const std::string a = R"(pub actor a {
    pub event spin(); pub event grow(n: int); pub event cross(n: int);
    state n(x: int); state big(x: int);
    rules { c(x) :- grow(x). c(x + 1) :- c(x). +n(x) :- c(x), x < 0. +n(1) :- cross(_), big(a), big(b), big(c), a + b + c < 0. }
    on spin() { while true { } }
    on cross(n) { sql insert into big select generate_series(1, $n); }
})";
    // Each level of the recursion has one row, and takes the memory of some, not of a frame of them (5 GB for 200,000 levels).
    const auto most_mb = [] {
        rusage u{};
        ::getrusage(RUSAGE_SELF, &u);
        return u.ru_maxrss >> 10;
    };
    const long before = most_mb();
    CHECK_THAT(error_in(db, a, "let x = a.new(); call x.grow(1);"), Catch::Matchers::StartsWith("the rules of `m.a` have made more than 10000000 rows in one entry"));
    CHECK(most_mb() < before + 2000);
    CHECK_THAT(error_in(db, a, "let x = a.new(); call x.cross(1000);"), Catch::Matchers::StartsWith("the rules of `m.a` have made more than 10000000 rows in one entry"));
    // It ends with the statement that runs the test.
    module(db, "module m;\n" + a + "\ntest \"spin\" { let x = a.new(); call x.spin(); }");
    exec(db, "set statement_timeout = 200");
    auto r = db.exec("select * from m.test()");
    REQUIRE_FALSE(r);
    CHECK(sql_message(r.error()) == "canceling statement due to statement timeout");
}

TEST_CASE("reeve actors: the views of a module's states go and come with it", "[reeve]")
{
    auto db = memory();
    module(db, "module m; pub actor a { pub state s(n: int); pub state t(n: int); }");
    const std::string_view names = "select table_name from information_schema.views where table_schema = 'm' order by 1";
    CHECK(rows(db, names) == "a_s\na_t");
    module(db, "module m; pub actor a { pub state s(n: int, more: text); state t(n: int); }");
    CHECK(rows(db, names) == "a_s");
    CHECK(rows(db, "select column_name from information_schema.columns where table_schema = 'm' and table_name = 'a_s' order by ordinal_position") == "actor\nn\nmore");
    exec(db, "drop module m");
    CHECK(rows(db, "select count(*) from information_schema.views where table_schema = 'm'") == "0");
}

// ---- Deem in an actor's rules (docs/deem-reeve-design.md)

// R2: two tables of the handlers are one open state of the machine, whoever writes it. Against a map, and with a body that is opened again after each entry.
TEST_CASE("reeve actors: an open state is what is known to be so and what is known not to be so", "[reeve][deem]")
{
    Bodies on(R"reeve(
module m;
pub actor house {
    event so(n: int); event not_so(n: int); event forget(n: int); event both(n: int, first: bool);
    event put(n: int); event deny(n: int); event drop_it(n: int); event drop_no(n: int);
    event move(n: int, to_n: int); event turn(); event back_and_forth(n: int); event refused(n: int);
    state hot(n: int) open;
    state sure(n: int, how: text);
    rules {
        +hot(n) :- so(n).
        +!hot(n) :- not_so(n).
        -hot(n) :- forget(n).
        +sure(n, "so") :- +hot(n).
        -sure(n, "not") :- +hot(n).
        +sure(n, "not") :- +!hot(n).
        -sure(n, "so") :- +!hot(n).
        -sure(n, h) :- -hot(n), sure(n, h).
    }
    on both(n, first) {
        if first { sql insert into hot values ($n); sql insert into not_hot values ($n); }
        else { sql insert into not_hot values ($n); sql insert into hot values ($n); }
    }
    on put(n) { sql insert into hot values ($n); }
    on deny(n) { sql insert into not_hot values ($n); }
    on drop_it(n) { sql delete from hot where n = $n; }
    on drop_no(n) { sql delete from not_hot where n = $n; }
    on move(n, to_n) { sql update hot set n = $to_n where n = $n; }
    on turn() { let was = rows(sql select n from hot); sql insert into hot select n from not_hot; for r in was { sql insert into not_hot values (${r.n}); } }
    on back_and_forth(n) { sql insert into not_hot values ($n); sql delete from not_hot; }
    on refused(n) { sql insert into not_hot values ($n); sql insert into hot values ($n + 1); reject("no"); }
}
)reeve");
    MapShelf shelf;
    const std::string id = "00000000-0000-0001-0000-000000000001";
    auto a = std::make_unique<reeve::ActorBody>(on.bench, id), b = std::make_unique<reeve::ActorBody>(on.bench, id);
    CHECK_FALSE(must(a->open(shelf)));
    must(b->begin());
    std::map<int, bool> known;
    std::mt19937 gen(20261231);
    const auto dice = [&](int n) { return int(gen() % unsigned(n)); };
    size_t turned = 0, denied = 0, gone = 0;
    for (int step = 0; step < 400; step++) {
        const int n = dice(5), to = dice(5), what = dice(12);
        std::string event;
        std::vector<reeve::Val> args{whole(n)};
        const auto was = known;
        bool ok = true;
        switch (what) {
            case 0: event = "so"; known[n] = true; break;
            case 1: event = "not_so"; known[n] = false; break;
            case 2: event = "forget"; known.erase(n); break;
            case 3: event = "both"; args.push_back(reeve::Val::of(to % 2 == 1)); known[n] = to % 2 == 0; break;
            case 4: event = "put"; known[n] = true; break;
            case 5: event = "deny"; known[n] = false; break;
            case 6: event = "drop_it"; if (known.contains(n) && known[n]) known.erase(n); break;
            case 7: event = "drop_no"; if (known.contains(n) && !known[n]) known.erase(n); break;
            case 8: event = "move"; args.push_back(whole(to)); if (known.contains(n) && known[n]) { known.erase(n); known[to] = true; } break;
            case 9: event = "turn"; args.clear(); for (auto& [k, v]: known) v = !v; break;
            case 10: event = "back_and_forth"; known.erase(n); std::erase_if(known, [](const auto& k) { return !k.second; }); break;
            default: event = "refused"; ok = false;
        }
        INFO("step " << step << ": " << event << " " << n << " " << to);
        for (auto* x: {a.get(), b.get()}) {
            auto r = on.take(*x, event, args);
            if (!ok) CHECK_FALSE(r);
            else if (!r) FAIL(sql_message(r.error()));
        }
        std::multiset<std::string> want;
        for (const auto& [k, v]: known) {
            want.insert(std::format("{}: {}", v ? "hot" : "not_hot", k));
            turned += was.contains(k) && was.at(k) != v;
            denied += !v;
        }
        for (const auto& [k, v]: was) gone += !known.contains(k);
        std::multiset<std::string> is, sure;
        std::istringstream lines(all(*b));
        for (std::string l; std::getline(lines, l);) (l.starts_with("sure") ? sure : is).insert(l);
        CHECK(is == want);
        // What the machine knows, by its own word.
        const auto& m = b->machine();
        const auto hot = size_t(m.declared().find_rel("hot"));
        for (const bool so: {true, false}) {
            std::set<int> has, must_have;
            m.rows(hot + (so ? 0 : 1), [&](std::span<const flow::Word> row) { has.insert(int(flow::int_of_word(row[0]))); });
            for (const auto& [k, v]: known) if (v == so) must_have.insert(k);
            CHECK(has == must_have);
        }
        must(a->write(shelf));
        a->done(true);
        a = std::make_unique<reeve::ActorBody>(on.bench, id);
        CHECK(must(a->open(shelf)));
        CHECK(must(a->differs()) == "");
        CHECK(all(*a) == all(*b));
    }
    CHECK(turned > 40);
    CHECK(denied > 200);
    CHECK(gone > 40);
}

TEST_CASE("reeve actors: what Deem has got, in an actor's rules", "[reeve][deem]")
{
    auto db = memory();
    module(db, R"reeve(
module m;
pub schema Meter { kwh: numeric }
pub actor house {
    pub event told(room: text, v: bool) said;
    pub event left(room: text);
    pub event works(who: text, at: date, cost: numeric);
    pub event road(p: int, q: int, km: int);
    pub event wonder(room: text);
    pub event shade(room: text);
    pub event meter(m: Meter, u: uuid);
    pub state hot(room: text) open dated;
    state jobs(who: text, at: date, cost: numeric);
    state free(day: date) open;
    state copied(who: text, at: date, cost: numeric);
    state roads(p: int, q: int, km: int);
    state log(what: text, why: text);
    state later(room: text);
    state far(p: int, km: bigint);
    state metered(m: Meter, u: uuid);
    timer again(at: timestamptz, room: text);
    rules {
        +hot(r) :- told(r, "true").
        +!hot(r) :- told(r, "false").
        -hot(r) :- left(r).
        +again(t + 60000000, r) :- told(r, _), now(t).
        +later(r) :- again(_, r), dated hot(r, since, _), now(t), t - since > 90000000.

        // Rules that exclude each other.
        .decl pays(who: text, pay: numeric) key who
        usual: pays(w, c) :- jobs(w, _, c).
        feast: pays(w, "0") :- jobs(w, "2026-12-31", _).
        .over feast usual
        +log(cat(w, " pays"), to_string(c)) :- +jobs(w, _, _), pays(w, c).

        // The least in a recursion.
        .decl dist(p: int, km: bigint) least km
        dist(1, 0).
        dist(q, d + k) :- dist(p, d), roads(p, q, k).
        +far(p, d) :- +roads(_, p, _), dist(p, d).

        // A component over what the actor has.
        .comp Many<T>(on(x: T)) {
            .decl many(n: number)
            many(n) :- n = count : { on(_) }.
        }
        .decl worker(w: text)
        worker(w) :- jobs(w, _, _).
        .init workers = Many<text>(worker)
        +log("workers", to_string(n)) :- works(_, _, _), workers.many(n).

        // Facts as values, a trace, what the machine says of its steps.
        explain(fact hot(r), "asked") :- wonder(r).
        explain(fact jobs(w, d, c), "a job") :- +jobs(w, d, c).
        explain(fact metered(m, u), "read") :- +metered(m, u).
        +sys_trace(fact hot(r), 1000) :- wonder(r).
        +sys_trace(fact told(r, "true"), 1000) :- told(r, "true").
        +log("end told", kind) :- sys_end(fact told(_, _), _, kind, _).
        +log(cat("end ", r), kind) :- sys_end(fact hot(r), _, kind, _).

        +jobs(w, d, c) :- works(w, d, c).
        +roads(p, q, k) :- road(p, q, k).
        +metered(m, u) :- meter(m, u).

        // A state of the rules' own, and since when it is there.
        .decl met(room: text) state dated
        +met(r) :- told(r, _).
        +log("met", cat(r, by)) :- wonder(_), dated met(r, t, by), now(n), n - t > 60000000.

        // What was ordered is taken back by the same fact, and an end is told with its text.
        explain(fact hot(r), "later") :- shade(r).
        -explain(fact hot(r), _) :- left(r).
        +log(w, "a rule knows") :- explain.failed(w, "asked", _).
        noted(fact jobs(w, d, c)) :- +jobs(w, d, c).
        parts(w, d, c) :- noted(fact jobs(w, d, c)).
        +copied(w, d, c) :- parts(w, d, c).
        explain(fact !hot(r), "not so") :- +!hot(r).
        +!free(d) :- works(_, d, _).
        explain(fact !free(d), "not so") :- +!free(d).
        .decl last(r: text, v: bool)
        last(r, v) :- told(r, v).
        +log(cat("cold ", r), "told") :- last(r, "false").
    }
    do explain(what: fact, why: text) once { log("${what}, ${why}"); fail("never", "never, ${why}"); }
    on explain.failed(what, why, error) { sql insert into log values ($what, $error); }
    pub fn known() { return rows(sql select 'so' as is, room from hot union all select 'not', room from not_hot order by 2, 1); }
    pub fn logged() { return rows(sql select what, why from log order by 1, 2); }
    pub fn ends() { return @[r.why for r in (sql select why from log where what like 'end %' order by why)]; }
    pub fn copies() { return rows(sql select * from copied); }
    pub fn dists() { return rows(sql select p, km from far order by p, km); }
    pub fn lasting() { return rows(sql select room from later order by 1); }
}
test "two sides" {
    let h = house.new();
    call h.told("kitchen", true);
    call h.told("hall", false);
    assert(ask h.known() == @[@{is: "not", room: "hall"}, @{is: "so", room: "kitchen"}], ask h.known());
    assert(value(sql select room from m.house_hot where actor = $h) == "kitchen");
    assert(value(sql select room from m.house_not_hot where actor = $h) == "hall");
    call h.told("kitchen", false);
    call h.left("hall");
    assert(ask h.known() == @[@{is: "not", room: "kitchen"}], ask h.known());
}
test "dates" {
    let h = house.new();
    call h.told("kitchen", true);
    pass("1 minute");
    assert(len(ask h.lasting()) == 0);
    call h.told("kitchen", true);
    pass("1 minute");
    assert(ask h.lasting() == @[@{room: "kitchen"}], ask h.lasting());
    call h.told("hall", true);
    call h.wonder("kitchen");
    assert(@[x.why for x in ask h.logged() if x.what == "met"] == @["kitchenself"], ask h.logged());
}
test "exceptions, the least, components" {
    let h = house.new();
    call h.works("ann", "2026-12-30" as date, 10.50);
    call h.works("bob", "2026-12-31" as date, 7);
    let l = ask h.logged();
    assert(l == @[@{what: "ann pays", why: "10.5"}, @{what: "bob pays", why: "0"}, @{what: "workers", why: "0"}, @{what: "workers", why: "1"}], l);
    call h.road(1, 2, 5);
    call h.road(2, 3, 5);
    call h.road(1, 3, 7);
    assert(ask h.dists() == @[@{p: 2, km: 5}, @{p: 3, km: 7}, @{p: 3, km: 10}], ask h.dists());
}
test "facts" {
    let h = house.new();
    call h.told("kitchen", true);
    call h.wonder("kitchen");
    call h.wonder("the \"big\" one");
    call h.works("ann", "2026-12-30" as date, 10.50);
    call h.meter(@{kwh: 1.5}, "00000000-0000-0001-0000-000000000009" as uuid);
    pass("0 seconds");
    let l = ask h.logged();
    let facts = @[x.what for x in l if x.why == "never, asked" or x.why == "never, a job" or x.why == "never, read"];
    assert(facts == @[
        "hot(\"kitchen\")", "hot(\"the \\\"big\\\" one\")", "jobs(\"ann\", \"2026-12-30\", \"10.5\")",
        "metered(\"{\\\"kwh\\\": 1.5}\", \"00000000-0000-0001-0000-000000000009\")"], l);
    assert(ask h.ends() == @["absent", "lost", "said"], ask h.ends());
    assert(@[x.what for x in l if x.why == "a rule knows"] == @["hot(\"kitchen\")", "hot(\"the \\\"big\\\" one\")"], l);
    assert(@[x.what for x in l if x.why == "never, not so"] == @["!free(\"2026-12-30\")"], l);
    assert(ask h.copies() == @[@{who: "ann", at: ${"2026-12-30" as date}, cost: 10.5}], ask h.copies());
}
test "an action of a fact is cancelled" {
    let h = house.new();
    call h.shade("attic");
    call h.shade("hall");
    call h.left("attic");
    pass("0 seconds");
    let l = ask h.logged();
    assert(@[x.what for x in l if x.why == "never, later"] == @["hot(\"hall\")"], l);
    call h.told("hall", false);
    pass("0 seconds");
    let more = ask h.logged();
    assert(more[0] == @{what: "!hot(\"hall\")", why: "never, not so"} and more[1] == @{what: "cold hall", why: "told"}, more);
}
)reeve");
    CHECK(failed(db) == "");
}

// What comes over to a new version: both sides of an open state, or neither where only one would.
// Texts for `.use`, in place of the library's.
DatalogLibrary library_with(std::map<std::string, std::string> texts)
{
    DatalogLibrary r;
    for (const auto& [name, text]: texts) r.names.push_back(name);
    r.text = [texts = std::move(texts)](std::string_view name) {
        const auto it = texts.find(std::string(name));
        return it == texts.end() ? std::nullopt : std::optional(it->second);
    };
    return r;
}

constexpr std::string_view Watched = R"reeve(
module m;
pub actor house {
    pub event told(room: text, v: bool);
    pub event left(room: text);
    pub event day(d: date, cost: numeric);
    event inner(n: int);
    state hot(room: text) open;
    state spent(d: date, cost: numeric);
    state calls(n: int);
    timer again(at: timestamptz, room: text);
    rules {
        +hot(r) :- told(r, "true").
        +!hot(r) :- told(r, "false").
        .decl warm(r: text)
        warm(r) :- hot(r), !cold(r).
        .decl cold(r: text)
        cold(r) :- hot(r), r = "cellar".
        warn(r, "it is hot") :- +hot(r).
        -warn(r, _) :- left(r).
        +again(t + 60000000, r) :- told(r, "true"), now(t).
        +spent(d, c) :- day(d, c).
        .decl dear(d: date)
        dear(d) :- spent(d, c), c != "1".
    }
    on told(room, v) { sql insert into calls select count(*) + 1 from calls; if room == "" { reject("which room?"); } }
    do warn(room: text, why: text) retry 5 { fail("later", "not now"); }
    pub fn known() { return rows(sql select room from hot order by 1); }
    pub fn called() { return value(sql select count(*) from calls); }
}
)reeve";

TEST_CASE("reeve actors: why, and what if, of an actor", "[reeve][deem][looks]")
{
    auto db = memory();
    module(db, std::string(Watched) + R"reeve(
fn why(h, f) { return value(sql select reeve_actor_why($h, $f)); }
fn would(h, f) { return value(sql select reeve_actor_would($h, $f)); }
test "why" {
    let h = house.new();
    call h.told("kitchen", true);
    call h.told("cellar", true);
    call h.told("hall", false);
    call h.day("2026-12-31" as date, 100.50);
    let w = why(h, "warm(\"kitchen\")");
    assert(w == "warm(\"kitchen\")  by line 16: warm(r) :- hot(r), !cold(r).\n  hot(\"kitchen\")  given\n  no may cold(\"kitchen\")\n", w);
    let n = why(h, " warm(\"cellar\"). ");
    assert(starts_with(n, "no warm(\"cellar\")\n  by line 16: warm(r) :- hot(r), !cold(r).  lacks one condition:\n"), n);
    assert(strpos(n, "IN THE WAY  may cold(\"cellar\")") > 0, n);
    assert(starts_with(why(h, "!hot(\"hall\")"), "!hot(\"hall\")  given"), why(h, "!hot(\"hall\")"));
    assert(why(h, "hot(\"hall\")") == "!hot(\"hall\")  given\n", why(h, "hot(\"hall\")"));
    let d = why(h, "dear(\"2026-12-31\")");
    assert(strpos(d, "spent(\"2026-12-31\", \"100.5\")  given") > 0, d);
    assert(starts_with(why(h, "dear(_)"), "dear(\"2026-12-31\")"), why(h, "dear(_)"));
}
test "would" {
    let h = house.new();
    call h.told("hall", false);
    let was = ask h.called();
    let w = would(h, "told(\"hall\", \"true\")");
    assert(w.does == @[@{action: "warn", args: @["hall", "it is hot"]}], w);
    assert(len(w.sends) == 0 and len(w.cancels) == 0, w);
    assert(@[x for x in w.came if x == "hot(\"hall\")" or x == "warm(\"hall\")" or x == "calls(2)"] == @["calls(2)", "hot(\"hall\")", "warm(\"hall\")"], w);
    assert(@[x for x in w.went if x == "!hot(\"hall\")"] == @["!hot(\"hall\")"], w);
    assert(would(h, "told(\"\", \"true\")") == @{refused: "which room?"}, would(h, "told(\"\", \"true\")"));
    // Rows of states, more facts than one, and one that goes.
    let s = would(h, "hot(\"attic\"). spent(\"2026-12-30\", \"200\").");
    assert(s.came == @["dear(\"2026-12-30\")", "hot(\"attic\")", "spent(\"2026-12-30\", \"200\")", "warm(\"attic\")"], s);
    let t = would(h, "-calls(1)");
    assert(t.came == @[] and t.went == @["calls(1)"], t);
    // Nothing of it is left.
    assert(ask h.known() == @[], ask h.known());
    assert(ask h.called() == was, ask h.called());
    call h.told("hall", true);
    let c = would(h, "left(\"hall\")");
    assert(c.cancels == @[@{action: "warn", args: @["hall", "it is hot"]}], c);
    call h.told("barn", true);
    let g = would(h, "-hot(\"hall\"). -hot(\"barn\").");
    assert(g.went == @["hot(\"barn\")", "hot(\"hall\")", "warm(\"barn\")", "warm(\"hall\")"], g);
}
)reeve");
    CHECK(failed(db) == "");
    const auto said = [&](std::string_view fn, std::string_view fact) {
        module(db, std::string(Watched) + "test \"t\" { let h = house.new(); let x = value(sql select " + std::string(fn) + "($h, '" + std::string(fact) + "')); }");
        return rows(db, "select coalesce(error->>'message' || coalesce(' (' || (error->>'hint') || ')', ''), 'none') from m.test()");
    };
    const std::string as = " (a fact is as rules write it: `hot(\"kitchen\").`)";
    CHECK(said("reeve_actor_why", "warm(_)") == "none");
    CHECK(said("reeve_actor_would", ".decl z(n: int) hot(\"a\")") == ".decl z(n: int) hot(\"a\"): this is no fact" + as);
    CHECK(said("reeve_actor_why", "nothing(1)").starts_with("nothing(1): "));
    CHECK(said("reeve_actor_why", "reeve_memo(_, _)").contains("there is no relation `reeve_memo`"));
    CHECK(said("reeve_actor_why", "hot(").starts_with("hot(: syntax error"));
    CHECK(said("reeve_actor_why", "warm(r) :- hot(r)") == "warm(r) :- hot(r): this is no fact" + as);
    CHECK(said("reeve_actor_why", "hot(\"a\"). hot(\"b\")").contains("one fact is asked about"));
    CHECK(said("reeve_actor_why", "spent(\"soon\", _)").starts_with("spent(\"soon\", _): "));
    CHECK(said("reeve_actor_would", "warm(\"a\")").starts_with("`warm` is no event, state or timer of the actor's"));
    CHECK(said("reeve_actor_would", "told(\"a\", _)").starts_with("a value of `told` is left open"));
    CHECK(said("reeve_actor_would", "-told(\"a\", \"true\")").starts_with("`told` is an event, and an event does not go"));
    CHECK(said("reeve_actor_would", "inner(1)") == "none");
    {
        const auto r = db.exec("select reeve_actor_why('no', 'hot(_)')");
        REQUIRE_FALSE(r);
        CHECK(sql_message(r.error()).starts_with("this database has no actors"));
    }
}

// What the answers have to name: facts as values, dates, timers, what another actor is sent, a rule of the library.
TEST_CASE("reeve actors: a look at all kinds of rows", "[reeve][deem][looks]")
{
    auto db = memory();
    db.set_library(library_with({{"words", "// Which.\n.comp Say<T>(on(x: T)) {\n    .decl say(x: T)\n    say(x) :- on(x).\n}\n"}}));
    module(db, R"reeve(
module m;
pub actor ear { pub event heard(n: int, what: text); }
pub actor a {
    pub event go(n: int);
    pub event tell_it(to: uuid);
    pub event busy(n: int);
    pub event closed(d: date, doc: any);
    state had(n: int) dated;
    state off(d: date) open;
    state docs(doc: any);
    state count(n: bigint);
    state costs(c: numeric);
    event paid(c: numeric);
    state seen(n: int) open;
    state ends(at: timestamptz, n: int);
    timer due(at: timestamptz, n: int);
    rules {
        .use words
        +had(n) :- go(n).
        may seen(n) :- n = range(0, 9).
        +!seen(n) :- go(n).
        +ends(t, n) :- due(t, n).
        .init w = words.Say<int>(had)
        .decl why(f: fact, n: int)
        why(fact !seen(n), n) :- !seen(n), n = range(0, 9).
        .decl since(n: int, t: instant)
        since(n, t) :- dated had(n, t, "self").
        +!off(d) :- closed(d, _).
        +docs(j) :- closed(_, j).
        .decl same(c: numeric)
        same(c) :- costs(c).
        +costs(c) :- paid(c).
        .decl of(f: fact) state
        +of(fact !off(d)) :- closed(d, _).
        .type P = [x: number, y: number]
        .decl at(p: P)
        at([n, 1]) :- had(n).
        note(n) :- busy(n).
        +sys_budget("r", 5) :- busy(_).
        .decl r(n: int)
        r(n) :- had(n).
        r(n + 1) :- r(n), n < 1.
        .decl part(x: float)
        part(0.5) :- had(_).  
    }
    do note(n: int) retry 3 { }
    on busy(n) { let x = next_id(); sql insert into count select count(*) from not_seen; }
    on tell_it(to) { send to.heard(1, "x"); }
}
fn why(h, f) { return value(sql select reeve_actor_why($h, $f)); }
fn would(h, f) { return value(sql select reeve_actor_would($h, $f)); }
test "why" {
    let x = a.new();
    call x.go(1);
    assert(why(x, "w.say(1)") == "w.say(1)  by line 24: .init w = words.Say<int>(had) (library/words.dl, line 4)\n  had(1)  given\n", why(x, "w.say(1)"));
    assert(starts_with(why(x, "why(_, 1)"), "why(!seen(1), 1)  by line 26: "), why(x, "why(_, 1)"));
    assert(starts_with(why(x, "why(fact !seen(1), 1)"), "why(!seen(1), 1)  by line 26: "), why(x, "why(fact !seen(1), 1)"));
    let n = why(x, "since(1, _)");
    assert(strpos(n, "\n  dated had(1, \"20") > 0 and strpos(n, "+00\", \"self\")") > 0, n);
    assert(starts_with(why(x, "now(_)"), "now(\"20") and strpos(why(x, "now(_)"), "+00\")") > 0, why(x, "now(_)"));
    assert(starts_with(why(x, "now(\"2020-01-01 00:00:00+00\")"), "no now(\"2020-01-01 00:00:00+00\")"), why(x, "now(\"2020-01-01 00:00:00+00\")"));
    assert(why(x, "part(_)") == "part(0.5)  by line 45: part(0.5) :- had(_).\n  had(1)  given\n", why(x, "part(_)"));
    assert(starts_with(why(x, "at(_)"), "at([..])  by "), why(x, "at(_)"));
    send x.closed("2026-12-31" as date, @{a: 1});
    send x.paid(2.50);
    assert(why(x, "docs(_)") == "docs(\"{\\\"a\\\": 1}\")  given\n", why(x, "docs(_)"));
    assert(starts_with(why(x, "same(_)"), "same(\"2.5\")  by "), why(x, "same(_)"));
    assert(why(x, "of(_)") == "of(!off(\"2026-12-31\"))  given\n", why(x, "of(_)"));
}
test "would" {
    let x = a.new();
    call x.go(1);
    // One that is known not to be so is so now, and the other way.
    let s = would(x, "seen(1)");
    assert(s.came == @["seen(1)"] and s.went == @["!seen(1)", "why(!seen(1), 1)"], s);
    let n = would(x, "!seen(2).");
    assert(n.came == @["!seen(2)", "why(!seen(2), 2)"] and n.went == @[], n);
    // A timer that is due fires, and one that is not is set.
    let d = would(x, "due(\"2020-01-01 00:00:00+00\", 5)");
    assert(d.came == @["ends(\"2020-01-01 00:00:00+00\", 5)"], d);
    let l = would(x, "due(\"2920-01-01 00:00:00+00\", 5)");
    assert(l.came == @["due(\"2920-01-01 00:00:00+00\", 5)"], l);
    // A handler sees one side; what the actor has for itself is not told of, and what the rules say to the machine is.
    let b = would(x, "seen(1). busy(4).");
    assert(b.came == @["count(0)", "seen(1)", "sys_budget(\"r\", 5)"] and b.does == @[@{action: "note", args: @[4]}], b);
    call x.go(7);
    call x.go(3);
    let g = would(x, "-had(7). -had(3).");
    assert(@[w for w in g.went if starts_with(w, "had") or starts_with(w, "w.")] == @["had(3)", "had(7)", "w.say(3)", "w.say(7)"], g);
    // What it would send, and to whom.
    let e = ear.new();
    let t = would(x, "tell_it(\"${e}\")");
    assert(t.sends == @[@{to: "${e}", event: "heard", args: @[1, "x"]}] and t.does == @[], t);
}
)reeve");
    CHECK(failed(db) == "");
    // In a test too the answer is for whoever may define the actor's module.
    module(db, "module k; actor a { event go(n: int); state had(n: int); rules { +had(n) :- go(n). } } test \"t\" { let h = a.new(); let x = value(sql select reeve_actor_why($h, 'had(_)')); }");
    CHECK(rows(db, "select ok, error->>'message' from k.test()") == "t|null");
    exec(db, "create role r login; grant usage on schema k to r; grant execute on all functions in schema k to r");
    {
        auto other = db.session();
        exec(other, "set session authorization r");
        CHECK(rows(other, "select ok, error->>'message' from k.test()") == "f|must be owner of module k");
    }
    // One that is stopped has no answer.
    exec(db, "set statement_timeout = '200ms'");
    module(db, "module n; actor a { event long(); on long() { while true { } } } test \"t\" { let h = a.new(); let x = value(sql select reeve_actor_would($h, 'long()')); fail(\"x\", \"${x}\"); }");
    const auto r = db.exec("select error->>'message' from n.test()");
    CHECK((r ? rows(db, "select error->>'message' from n.test()") : std::string(sqlstate(r.error()))) == "57014");
}

// Who looks changes nothing: of two actors with the same story one is asked all the time.
TEST_CASE("reeve actors: a look leaves no trace", "[reeve][deem][looks]")
{
    Bodies one(Watched), two(Watched);
    size_t whys = 0, woulds = 0;
    for (uint64_t seed = 1; seed <= 25; seed++) {
        INFO("seed " << seed);
        std::mt19937_64 random(seed);
        const auto dice = [&](uint64_t n) { return random() % n; };
        reeve::ActorBody a(one.bench, std::string(Id)), b(two.bench, std::string(Id));
        must(a.begin());
        must(b.begin());
        const auto room = [&] { return std::string(1, char('a' + dice(3))); };
        const auto truth = [](bool v) { return reeve::Val::of(v); };
        for (int step = 0; step < 12; step++) {
            const std::string r = room();
            const bool v = dice(2);
            const uint64_t what = dice(3);
            const auto tell = [&](Bodies& on, reeve::ActorBody& x) {
                return what == 2 ? on.take(x, "left", {reeve::Val::of_text(r)}) : on.take(x, "told", {reeve::Val::of_text(r), truth(v)});
            };
            const auto x = must(tell(one, a)), y = must(tell(two, b));
            REQUIRE(x.size() == y.size());
            for (size_t i = 0; i < x.size(); i++) CHECK(x[i].bytes == y[i].bytes);
            for (size_t n = dice(3); n > 0; n--) {
                const std::string q = room();
                if (dice(2)) {
                    for (const auto* of: {"warm", "cold", "hot", "!hot", "warn", "told"}) {
                        auto t = a.why(std::format("{}(\"{}\"{})", of, q, std::string_view(of) == "warn" || std::string_view(of) == "told" ? ", _" : ""));
                        if (!t) FAIL(sql_message(t.error()));
                        whys += !t->empty();
                    }
                }
                else {
                    auto t = a.would(std::format("told(\"{}\", \"{}\"). left(\"new {}\").", q, dice(2) ? "true" : "false", dice(1000)), one.now + int64_t(dice(3)) * 60'000'000);
                    if (!t) FAIL(sql_message(t.error()));
                    woulds++;
                }
            }
            CHECK(all(a) == all(b));
            CHECK(must(a.differs()) == "");
            CHECK(a.wake() == b.wake());
        }
    }
    CHECK(whys > 500);
    CHECK(woulds > 80);
}

TEST_CASE("reeve actors: the library in an actor's rules", "[reeve][deem][kept]")
{
    auto db = memory();
    db.set_library(deem::library());
    module(db, R"reeve(
module m;
const period = interval("1 minute");
const hour = interval("1 hour");
pub actor house {
    pub event told(room: text, v: bool);
    state hot(room: text) open;
    state log(what: text, room: text);
    rules {
        .use time
        +hot(r) :- told(r, "true").
        +!hot(r) :- told(r, "false").
        .init hots = time.Held<text>(hot)
        hots.span($period).
        +log("came", r) :- hots.came(r, _).
        +log("since", r) :- +hots.since(r, t), now(t).
    }
    pub fn logged() { return @[r.room for r in (sql select room from log where what = 'came' order by room)]; }
    pub fn began() { return value(sql select count(*) from log where what = 'since'); }
}
pub actor desk {
    pub event matter(c: int, a: text);
    pub event ice(c: int);
    pub event finds(c: int, n: int);
    state slip(c: int);
    state may_be(c: int, n: int);
    state log(what: text, c: int);
    rules {
        .use commit
        .use question
        +slip(c) :- ice(c).
        +may_be(c, 1) :- matter(c, _).
        .decl like(c: int, p: int)
        like(1, 2) :- slip(77).
        .decl reason(c: int, f: fact)
        reason(c, fact slip(c)) :- slip(c).
        .init held = commit.Commit<int, text>(like, reason)
        held.span($hour).
        +held.decide(c, a) :- matter(c, a).
        +log(cat("bound ", a), c) :- +held.bound(c, a).
        +log(cat("free ", a), c) :- -held.bound(c, a).
        refuse(c) :- held.refused(c, _).

        .decl way(c: int, n: number, f: fact)
        way(c, n, fact slip(c)) :- may_be(c, n).
        .decl worth(c: int, n: number, w: number)
        worth(c, n, 5) :- may_be(c, n).
        .decl wrong(f: fact)
        wrong(fact slip(c)) :- slip(c), c > 100.
        .init asks = question.Question<int>(way, worth, wrong)
        asks.limit($period).
        ask(c, n) :- asks.put(c, n).
        +asks.answer(c, n, fact slip(c)) :- finds(c, n).
        +log("said", c) :- asks.said(c, _, _).
        +log(how, c) :- +asks.closed(c, _, how).
    }
    do refuse(c: int) once { log("refused ${c}"); }
    do ask(c: int, n: bigint) once { log("asked ${c}"); }
    pub fn logged() { return @["${r.what} ${r.c}" for r in (sql select what, c from log order by c, what)]; }
}
test "held" {
    let h = house.new();
    call h.told("kitchen", true);
    call h.told("hall", true);
    pass("30 seconds");
    call h.told("hall", false);
    assert(ask h.logged() == @[], ask h.logged());
    pass("30 seconds");
    assert(ask h.logged() == @["kitchen"], ask h.logged());
    assert(ask h.began() == 2, ask h.began());
}
test "bound" {
    let d = desk.new();
    call d.matter(1, "go");
    call d.matter(1, "stay");
    call d.matter(200, "go");
    call d.finds(200, 1);
    call d.finds(1, 1);
    pass("2 minutes");
    let l = ask d.logged();
    assert(l == @["answered 1", "bound go 1", "said 1", "bound go 200", "late 200"], l);
    pass("1 hour");
    let after = ask d.logged();
    assert(len(@[x for x in after if x == "free go 1" or x == "free go 200"]) == 2, after);
}
)reeve");
    CHECK(failed(db) == "");
    CHECK(rows(db, "select name, text like '%.comp %' from m.library() order by 1") == "commit|t\nquestion|t\ntime|t");
    CHECK(rows(db, "select library from reeve_modules") == "commit, question, time");
}

TEST_CASE("reeve actors: the texts of the library stay with the module", "[reeve][deem][kept]")
{
    auto db = memory();
    const auto text = [](std::string_view said) { return std::format("// Which.\n.comp Say<T>(on(x: T)) {{\n    .decl say(x: T, w: symbol)\n    say(x, \"{}\") :- on(x).\n}}\n", said); };
    const std::string head = R"reeve(
module m;
pub actor a {
    pub event go(n: int);
    state log(n: int, w: text);
    rules {
        .use words
        .decl gone(n: int)
        gone(n) :- go(n).
        .init w = words.Say<int>(gone)
        +log(n, w) :- w.say(n, w).
    }
    pub fn said() { return value(sql select w from log); }
}
pub fn five() { return 5; }
test "t" {
    let x = a.new();
    call x.go(1);
    fail("x", ask x.said());
}
)reeve";
    const std::string says = "select error->>'message' from m.test()";
    CHECK(refused(db, head).starts_with("line 7:9: rules: '.use words': there is no library here"));
    db.set_library(library_with({{"words", text("one")}, {"more", text("other")}}));
    module(db, head);
    CHECK(rows(db, says) == "one");
    CHECK(rows(db, "select name, text like '%\"one\"%' from m.library()") == "words|t");
    CHECK(rows(db, "select library from reeve_modules") == "words");
    // It reads, and is nobody's to call from outside.
    CHECK(rows(db, "select reeve_interface('m')::text like '%\"library\"%'") == "f");
    exec(db, "begin read only");
    CHECK(rows(db, "select name from m.library()") == "words");
    CHECK(rows(db, "select m.five()") == "5");
    exec(db, "commit");
    CHECK(!db.calls_writing_function("select name from m.library()"));
    CHECK(!db.calls_writing_function("select m.five()"));
    // The server has another library, or none; what is there runs as it was, and so does another session.
    db.set_library(library_with({{"words", text("two")}}));
    exec(db, "comment on schema m is 'x'");
    CHECK(rows(db, says) == "one");
    auto other = db.session();
    CHECK(rows(other, says) == "one");
    db.set_library(library_with({}));
    CHECK(rows(db, says) == "one");
    CHECK(refused(db, head) == "line 7:9: rules: the library has no text 'words'; it has none");
    CHECK(rows(db, says) == "one");
    // Defined again, by the same text, it has them anew.
    db.set_library(library_with({{"words", text("two")}}));
    module(db, head);
    CHECK(rows(db, says) == "two");
    CHECK(rows(other, says) == "two");
    // Made by its functions, as a dump has them: with what it had.
    const std::string made = rows(db, "select string_agg(pg_get_functiondef(p.oid), ';' order by proname) from pg_proc p where pronamespace = 'm'::regnamespace and proname in ('module', 'library', 'test')");
    db.set_library(library_with({{"words", text("three")}}));
    auto copy = memory();
    exec(copy, "create schema m");
    exec(copy, made);
    CHECK(rows(copy, says) == "two");
    // Rules that use none: there is no such function, and the name is free.
    module(db, "module m; pub fn library() { return 5; }");
    CHECK(rows(db, "select m.library()") == "5");
    CHECK(rows(db, "select library from reeve_modules") == "null");
    std::string taken = head;
    CHECK(refused(db, taken + "pub fn library() { return 5; }\n") ==
          "line 21:8: SQL would know two things as `m.library` (it has the texts of Deem's library that the rules use: rename the function)");
    module(db, head);
    CHECK(rows(db, says) == "three");
    exec(db, "drop function m.library()");
    {
        const auto r = db.exec(says);
        REQUIRE_FALSE(r);
        CHECK(sql_message(r.error()) == "module m: line 7:9: rules: the library has no text 'words'; it has none");
    }
    CHECK(rows(db, "select error from reeve_modules").contains("the library has no text 'words'; it has none"));
    module(db, head);
    exec(db, "drop module m");
    CHECK(rows(db, "select count(*) from pg_proc p join pg_namespace n on n.oid = pronamespace where nspname = 'm'") == "0");
}

TEST_CASE("reeve actors: what is wrong in a text of the library, and where", "[reeve][deem][kept]")
{
    auto db = memory();
    db.set_library(library_with({
        {"bad", "// Bad.\n.comp C<T>(on(x: T)) {\n    .decl y(x: T)\n    y(z) :- on(x).\n}\n"},
        {"badly", "// Well.\n.comp C<T>(on(x: T)) {\n    .decl y(x: T)\n    y(x) :- on(x).\n}\n"},
        {"odd", "// Odd.\n.comp C<T>(on(x: T)) {\n    .decl y(x: number)\n    y(x) :- on(x).\n}\n"},
        {"torn", "// Torn.\n.comp C<T>(on(x: T)) {\n    .decl y(x: \n}\n"},
        {"late", "// Late.\n.comp C<T>(on(x: T)) {\n    .decl y(x: T) state\n    y(x) :- on(x).\n}\n"},
    }));
    const auto rules = [&](std::string_view r) { return refused(db, "module r;\nactor a { event e(n: int); event f(w: text); state s(n: int); state t(w: text);\nrules {\n" + std::string(r) + "\n}\n}"); };
    CHECK(rules("+s(n) :- e(n).\n.use bad\n.init c = bad.C<int>(s)").starts_with("line 6:1: rules: "));
    CHECK(rules("+s(n) :- e(n).\n.use bad\n.init c = bad.C<int>(s)").contains(" (library/bad.dl, line 4)"));
    CHECK(rules("+s(n) :- e(n).\n.use bad\n.use badly\n.init d = badly.C<int>(s)\n.init c = bad.C<int>(s)").starts_with("line 8:1: rules: "));
    CHECK(rules("+t(n) :- f(n).\n.use odd\n.init c = odd.C<text>(t)").contains(" (library/odd.dl, line 4)"));
    CHECK(rules("+t(n) :- f(n).\n.use odd\n.init c = odd.C<text>(t)").starts_with("line 6:1: rules: "));
    CHECK(rules("+s(n) :- e(n).\n.use torn").starts_with("line 5:1: rules: syntax error"));
    CHECK(rules("+s(n) :- e(n).\n.use torn").contains(" (library/torn.dl, line "));
    CHECK(rules("+s(n) :- e(n).\n.use late\n.init c = late.C<int>(s)").contains(" (library/late.dl, line 4)"));
    CHECK(rules("+s(n) :- e(n).\n.use no").starts_with("line 5:1: rules: the library has no text 'no'; it has "));
    CHECK(rules(".decl r(n: int) input").contains("`r`: rules in a module read no files"));
    // Rules that run once, the same.
    CHECK(refused(db, "module r;\nrules q(a: relation) {\n.use bad\n}") == "none");
    CHECK(refused(db, "module r;\nrules q(a: relation) {\n.use torn\n}").starts_with("line 3:1: rules: syntax error"));
    CHECK(refused(db, "module r;\nrules q(a: relation) {\n.decl b(x: int)\nb(x) :- a(x).\n.use late\n.init c = late.C<int>(b)\n}").starts_with("line 6:1: rules: `c.y` is a state, which belongs to an actor"));
}

TEST_CASE("reeve: what a component of the library is given by facts", "[reeve][deem][kept][called]")
{
    auto db = memory();
    db.set_library(library_with({{"near", "// Near.\n.comp Near(on(x: number)) {\n    .decl span(n: number) input\n    .decl near(x: number, y: number)\n    near(x, y) :- on(x), on(y), span(n), x < y, y <= x + n.\n}\n"}}));
    module(db, "module m;\npub rules q(a: relation) {\n.use near\n.decl b(x: int)\nb(x) :- a(x).\n.init w = near.Near(b)\nw.span(2).\nis(x, y) :- w.near(x, y).\n}\npub fn f() { return rows(q(sql values (1), (3), (6)).is); }");
    CHECK(rows(db, "select m.f()") == R"([{"x": 1, "y": 3}])");
}

// What the rules are in a machine is made once.
TEST_CASE("reeve: rules in a machine are kept by the session", "[reeve][deem][called]")
{
    auto outer = must(session_impl::make_bench(""));
    must(outer->run(1, 0, {}, [&](Ctx& ctx, Storage&) -> Expected<void> {
        const std::string text = "module m; rules r(a: relation) { .decl k(x: int, y: int) key x k(x, 1) :- a(x). j(x) :- k(x, _). } fn k(q: relation) { return rows(r(q).k); } fn j(q: relation) { return rows(r(q).j); }";
        auto parsed = reeve::parse_module(text);
        REQUIRE(parsed.module);
        const auto program = reeve::compile(parsed.module, text);
        reeve::Run run(ctx);
        auto& kept = reeve::state_of(*ctx.session).called;
        const auto call = [&](int fn, const std::string& column) -> Expected<void> {
            const auto q = reeve::parse_module("module q; fn q() { return sql select 1 as " + column + "; }");
            REQUIRE(q.module);
            const auto p = reeve::compile(q.module, "module q; fn q() { return sql select 1 as " + column + "; }");
            LOGOS_TRY(auto is, run.call(p, 0, {}));
            LOGOS_TRY(const auto r, run.call(program, fn, {std::move(is)}));
            CHECK(must(reeve::show(r)).contains("1"));
            return {};
        };
        LOGOS_TRY_VOID(call(0, "x"));
        REQUIRE(kept.size() == 1);
        const auto first = kept.begin()->second;
        LOGOS_TRY_VOID(call(0, "x"));
        CHECK(kept.size() == 1);
        CHECK(kept.begin()->second == first);
        LOGOS_TRY_VOID(call(1, "x"));
        CHECK(kept.size() == 2);
        for (int i = 0; i < 300; i++) {
            LOGOS_TRY_VOID(call(0, std::format("c{}", i)));
            REQUIRE(kept.size() <= 200);
        }
        return {};
    }));
}

TEST_CASE("reeve: a module's rules with the library", "[reeve][deem][kept][called]")
{
    auto db = memory();
    db.set_library(library_with({{"words", "// Which.\n.comp Say<T>(on(x: T)) {\n    .decl say(x: T, w: symbol)\n    say(x, \"one\") :- on(x).\n}\n"}, {"bad", "// Bad.\n.comp C<T>(on(x: T)) {\n    .decl y(x: T) key x\n    y(x) :- on(x).\n}\n"}}));
    const std::string head = "module m;\npub rules q(a: relation) {\n.use words\n.decl b(x: int)\nb(x) :- a(x).\n.init w = words.Say<int>(b)\nsaid(x, t) :- w.say(x, t).\n}\n";
    module(db, head + "pub fn f() { return rows(q(sql select 5 as n).said); }");
    const std::string one = R"([{"t": "one", "x": 5}])";
    CHECK(rows(db, "select m.f()") == one);
    CHECK(rows(db, "select name from m.library()") == "words");
    CHECK(rows(db, "select reeve_why('m.q(sql select 5 as n).said', '{\"x\": 5}')") ==
          "said(5, \"one\")  by line 7: said(x, t) :- w.say(x, t).\n  w.say(5, \"one\")  by line 6: .init w = words.Say<int>(b) (library/words.dl, line 4)\n    b(5)  by line 5: b(x) :- a(x).\n      a(5)  given\n");
    db.set_library(library_with({}));
    auto other = db.session();
    CHECK(rows(other, "select m.f()") == one);
    CHECK(refused(db, head) == "line 3:1: rules: the library has no text 'words'; it has none");
    db.set_library({});
    CHECK(refused(db, head).starts_with("line 3:1: rules: '.use words': there is no library here"));
    // What a machine refuses in a text of the library.
    db.set_library(library_with({{"bad", "// Bad.\n.comp C<T>(on(x: T)) {\n    .decl y(x: T, n: number) key x\n    y(x, 1) :- on(x).\n    y(1, 2).\n}\n"}}));
    module(db, "module m;\npub rules q(a: relation) {\n.use bad\n.decl b(x: int)\nb(x) :- a(x).\n.init w = bad.C<int>(b)\nsaid(x) :- w.y(x, _).\n}\npub fn f() { return rows(q(sql select 5 as n).said); }");
    const auto r = db.exec("select m.f()");
    REQUIRE_FALSE(r);
    CHECK(sql_message(r.error()) == "rules `q`, line 6: 'w.y' has a key, and rules derive it: a rule can carry a fact over from an input (library/bad.dl, line 5)");
}

TEST_CASE("reeve actors: an open state and a new version", "[reeve][deem][versions]")
{
    const std::string head = "module m; pub actor a { event go(n: int); ", old = head + R"reeve(
    state hot(n: int) open;
    state known(n: int);
    state seen(n: int) dated;
    on go(n) { sql insert into hot values ($n); sql insert into not_hot values ($n + 10); sql insert into known values ($n); sql insert into seen values ($n); }
})reeve";
    Bodies from(old);
    reeve::ActorBody b(from.bench, std::string(Id));
    must(b.begin());
    must(from.take(b, "go", {whole(1)}));
    must(from.take(b, "go", {whole(2)}));
    const auto goes = [&](const std::string& items) {
        INFO(items);
        Bodies to(head + items + " }");
        auto r = over(to, b, from.now);
        return r.error == "none" ? all(*r.body) : r.error;
    };
    const std::string rest = "state known(n: int); state seen(n: int) dated; ";
    CHECK(goes(rest + "state hot(n: int) open;") == all(b));
    CHECK(all(b) == "hot: 1\nhot: 2\nknown: 1\nknown: 2\nnot_hot: 11\nnot_hot: 12\nseen: 1\nseen: 2\n");
    // A plain state has no place for what is known not to be so.
    CHECK(goes(rest + "state hot(n: int);").contains("the state `not_hot` of the actor's version has no place in the new one"));
    CHECK(goes(rest + "state hot(n: int); state not_hot(n: int);").contains("the state `not_hot`"));
    CHECK(goes(rest + "state hot(n: int); state cold(n: int); on upgrade(not_hot) { for r in not_hot { sql insert into cold values (${r.n}); } }") ==
          "cold: 11\ncold: 12\nhot: 1\nhot: 2\nknown: 1\nknown: 2\nseen: 1\nseen: 2\n");
    // What was plain is known to be so, and dates come and go.
    CHECK(goes("state known(n: int) open; state seen(n: int); state hot(n: int) open dated;") == all(b));
}

TEST_CASE("reeve actors: states and timers of the rules' own", "[reeve][deem][versions][own]")
{
    const std::string head = R"reeve(module m; pub actor a { event go(n: int); event off(n: int); state log(n: int, w: text); do told(n: int) once { } rules {
        .decl on(n: int) state open
        may on(n) :- n = range(0, 100).
        .decl due(t: instant, n: int, why: fact) timer
        .decl kept(f: fact) state
        +on(n) :- go(n).
        +!on(n) :- off(n).
        +kept(fact go(n)) :- go(n).
        +due(t + 1000, n, fact go(n)) :- go(n), now(t).
    )reeve";
    const std::string rest = "+log(n, \"due\") :- due(_, n, fact go(n)). told(n) :- due(_, n, _). +log(n, \"off\") :- go(77), !on(n), n = range(0, 100). +log(n, \"on\") :- go(77), on(n). +log(n, \"kept\") :- go(77), kept(fact go(n)). } }";
    Bodies from(head + rest);
    reeve::ActorBody b(from.bench, std::string(Id));
    must(b.begin());
    CHECK(!b.wake());
    must(from.take(b, "go", {whole(1)}));
    must(from.take(b, "off", {whole(2)}));
    const int64_t first = from.now + 1000;
    CHECK(b.wake() == first);
    // The states, and how often the action was ordered.
    const auto now_has = [](const reeve::ActorBody& of) {
        std::string s, line;
        int told = 0;
        for (std::istringstream in(all(of)); std::getline(in, line);) {
            if (!line.starts_with("own ")) s += line + "\n";
            told += line.starts_with("own 1:") && line.contains("told");
        }
        return told ? s + std::format("told: {}\n", told) : s;
    };
    // It is due, once.
    {
        Bodies on(head + rest);
        reeve::ActorBody c(on.bench, std::string(Id));
        must(c.begin());
        must(on.take(c, "go", {whole(1)}));
        on.now += 999;
        must(on.give(c, {}, true));
        CHECK(all(c) == "");
        on.now += 1;
        must(on.give(c, {}, true));
        CHECK(now_has(c) == "log: 1 due\ntold: 1\n");
        CHECK(!c.wake());
        // One whose step fails goes, and nobody hears of it; one that is not due stays.
        must(on.take(c, "go", {whole(5)}));
        on.now += 10;
        must(on.take(c, "go", {whole(6)}));
        std::vector<actors::Message> out;
        must(c.skip({99, on.now + 990, true, {}}, out));
        CHECK(c.wake() == on.now + 1000);
        must(c.skip({100, on.now + 5000, true, {}}, out));
        CHECK(!c.wake());
        CHECK(now_has(c) == "log: 1 due\ntold: 1\n");
    }
    // A new version has them, a timer that is due meanwhile fires with the entry, and what is declared otherwise is told of.
    const auto goes = [&](const std::string& text, int64_t now, const std::string& event = "go") {
        INFO(text);
        Bodies to(text);
        auto r = over(to, b, now);
        REQUIRE(r.error == "none");
        std::string lost;
        for (const auto& m: r.out) {
            const auto x = must(reeve::read_from_body(m.bytes));
            if (const auto* l = std::get_if<reeve::LostMessage>(&x)) lost += l->event + ": " + l->why + "\n";
        }
        const std::string at = now_has(*r.body);
        const bool waits = r.body->wake().has_value();
        to.now = now;
        must(to.take(*r.body, event, {whole(77)}));
        return at + (waits ? "waits\n" : "") + lost + now_has(*r.body);
    };
    const std::string known = "log: 1 kept\nlog: 1 on\nlog: 2 off\n";
    CHECK(goes(head + "+log(0, \"new\") :- off(0). " + rest, first - 1) == "waits\n" + known);
    CHECK(goes(head + "+log(0, \"new\") :- off(0). " + rest, first) == "log: 1 due\ntold: 1\nlog: 1 due\n" + known + "told: 1\n");
    std::string other = head + rest;
    other.replace(other.find("on(n: int) state open"), 21, "on(k: int) state open");
    CHECK(goes(other, first - 1) ==
          "waits\nupgrade: `on`, which the rules declare for themselves, is another one in the new version or is not in it: 2 of its rows are gone\nlog: 1 kept\n");
    CHECK(goes("module m; pub actor a { event go(n: int); state log(n: int, w: text); }", first).contains("`kept`, which the rules declare for themselves, is another one in the new version or is not in it: 1 of its rows is gone"));
    // A fact of a relation that is another one now has no place there.
    other = head + rest;
    for (size_t at = 0; (at = other.find("go(", at)) != std::string::npos; at += 5) other.replace(at, 3, "went(");
    CHECK(goes(other, first - 1, "went").contains("`kept`, which the rules declare for themselves, is another one in the new version or is not in it: 1 of its rows is gone"));
}

TEST_CASE("reeve actors: what of the rules' own fits a new version", "[reeve][deem][versions][own]")
{
    // What was lost, and what the new version's rules log.
    const auto goes = [&](const std::string& old, const std::string& is) {
        INFO(old << "\n->\n" << is);
        const auto module = [](const std::string& rules) { return "module m; pub actor a { event go(n: int); state log(n: int, w: text); rules {\n" + rules + "\n} }"; };
        Bodies from(module(old));
        reeve::ActorBody b(from.bench, std::string(Id));
        must(b.begin());
        must(from.take(b, "go", {whole(1)}));
        from.now += 10;
        Bodies to(module(is));
        auto r = over(to, b, from.now);
        REQUIRE(r.error == "none");
        std::string lost;
        for (const auto& m: r.out) {
            const auto x = must(reeve::read_from_body(m.bytes));
            if (const auto* l = std::get_if<reeve::LostMessage>(&x)) lost += "lost " + l->why.substr(0, l->why.find(',')) + "\n";
        }
        to.now = from.now + 10;
        must(to.take(*r.body, "go", {whole(77)}));
        return lost + all(*r.body);
    };
    const auto same = [&](const std::string& rules) { return goes(rules, rules); };
    // By the types of its columns, all the way down.
    const std::string deep = ".type P = [x: number, y: number]\n.type Q = [p: P, n: number]\n.decl at(q: Q) state\n+at([[n, 2], 3]) :- go(n), n < 9.\n+log(n, \"at\") :- go(77), at([[n, _], _]).";
    CHECK(same(deep) == "log: 1 at\n");
    std::string other = deep;
    other.replace(other.find("x: number"), 1, "z");
    CHECK(goes(deep, other) == "lost `at`\n");
    const std::string sums = ".type S = A {x: number} | B {}\n.decl sh(s: S) state\n+sh($A(n)) :- go(n), n < 9.\n+log(n, \"sh\") :- go(77), sh($A(n)).";
    CHECK(same(sums) == "log: 1 sh\n");
    other = sums;
    other.replace(other.find("| B {}"), 6, "| B {} | C {}");
    CHECK(goes(sums, other) == "lost `sh`\n");
    other = sums;
    other.replace(other.find("x: number"), 1, "z");
    CHECK(goes(sums, other) == "lost `sh`\n");
    // A timer is no state.
    const std::string due = ".decl due(t: instant, n: int) timer\n+due(t + 1000, n) :- go(n), now(t).";
    CHECK(goes(due, ".decl due(t: instant, n: int) state\n+log(n, \"there\") :- go(77), due(_, n).") == "lost `due`\n");
    // Facts that no rule of the new version makes, but whose relations are the same.
    const std::string reads = ".decl kept(f: fact) state\n+log(1, \"kept\") :- go(77), kept(_).\n", open = ".decl o(n: int) state open\nmay o(n) :- n = range(0, 9).\n";
    CHECK(goes(reads + "+kept(fact go(n)) :- go(n), n < 9.", reads) == "log: 1 kept\n");
    CHECK(goes(reads + open + "+kept(fact !o(n)) :- go(n), n < 9.", reads + open) == "log: 1 kept\n");
    CHECK(goes(reads + open + "+kept(fact !o(n)) :- go(n), n < 9.", reads) == "lost `kept`\n");
    // The dates begin anew.
    CHECK(same(".decl s(n: int) state dated\n+s(n) :- go(n), n < 9.\n+log(n, by) :- go(77), dated s(n, _, by).") == "log: 1 world\n");
}

TEST_CASE("reeve actors: words for states and events that are refused, and how", "[reeve][deem]")
{
    auto db = memory();
    const auto actor = [&](std::string_view items) { return refused(db, "module r;\nactor a { event e(n: int); on e(n) { }\n" + std::string(items) + "\n}"); };
    CHECK(actor("state s(n: int) open dated; event f(n: int) said; timer t(at: timestamptz);") == "none");
    CHECK(actor("event f(n: int) open;") == "line 3:17: `f` is an event, and `open` is for a state");
    CHECK(actor("state s(n: int) said;") == "line 3:17: `s` is a state, and `said` is for an event");
    CHECK(actor("timer t(at: timestamptz) dated;") == "line 3:26: `t` is a timer, and `dated` is for a state");
    CHECK(actor("state s(n: int) open open;") == "line 3:22: `open` is there already");
    CHECK(actor("state s(n: int) key n;") == "line 3:17: `key` is for a relation that rules derive, and `s` is a state (in the rules: `.decl name(..) key ..`)");
    CHECK(actor("state s(n: int) open; state not_s(n: int);").starts_with("line 3:7: `s` is an open state, whose rows that are known not to be so are the table `not_s`"));
    CHECK(actor("do act(f: fact?) once { }").contains("a fact is never null"));
    CHECK(actor("event f(x: fact);").contains("there is no type `fact` (write `text`)"));
    const auto rules = [&](std::string_view r) { return actor("state s(n: int) open; state t(n: int); state d(n: int) dated;\nrules {\n" + std::string(r) + "\n}\ndo act(n: int) once { }"); };
    CHECK(rules("+s(n) :- e(n). +!s(n) :- e(n), !s(n + 1). act(n) :- d(n), dated d(n, _, _).") == "none");
    CHECK(rules("act(n) :- not_s(n).") == "line 5:11: rules: `not_s` is a table of the handlers (a rule asks by `!s(..)` and says it by `+!s(..)`)");
    CHECK(rules("+not_s(n) :- e(n).").contains("`not_s` is a table of the handlers"));
    CHECK(rules("act(n) :- dated t(n, _, _).").contains("it is not kept since when `t` has its rows (write `state t(..) dated;`)"));
    CHECK(rules(".decl go(n: int) action\ngo(n) :- e(n).") == "line 5:7: rules: `go` is declared as an action, and an actor's are its functions (`do go(..) once { .. }`)");
    CHECK(rules(".comp C(on(x: int)) { .decl y(x: int) action y(x) :- on(x). }\n.init c = C(e)\nact(n) :- c.y(n).") == "none");
    CHECK(rules("act(n) :- reeve_memo(n, _).").contains("there is no relation `reeve_memo`"));
    CHECK(rules("act(n) :- reeve_ledger(n, _).").contains("there is no relation `reeve_ledger`"));
    CHECK(rules("+!t(n) :- e(n).").starts_with("line 5:"));
    CHECK(rules(".comp C(on(x: int)) { .decl y(x: int) y(x) :- on(x). }\n.init c = C(some)\nsome(n) :- e(n).").ends_with("there is no such relation (a component is given what the actor has or what the rules declare: `.decl name(..)`)"));
    CHECK(rules(".use time").starts_with("line 5:"));
    CHECK(rules("act(n) :- e(n), sys_would(1, fact act(n), 5).").starts_with("line 5:"));
    CHECK(rules("+sys_trace(fact nothing(n), 5) :- e(n).").starts_with("line 5:"));
    CHECK(rules("+sys_trace(fact e(n, n), 5) :- e(n).").starts_with("line 5:"));
    CHECK(rules("+sys_trace(fact e(\"x\"), 5) :- e(_).").starts_with("line 5:"));
}

namespace {

// A house whose rules learn others.
constexpr std::string_view Learns = R"reeve(module m; pub actor house {
    pub event told(room: text); pub event left(room: text); pub event learn(name: text, rules: text); pub event forget(name: text); pub event spare(name: text, n: int);
    pub event wake(n: int);
    state hot(room: text); state cold(room: text) open; state log(what: text); timer bell(at: timestamptz, n: int);
    rules {
        +hot(r) :- told(r).
        -hot(r) :- left(r).
        +sys_program(n, t) :- learn(n, t).
        -sys_program(n, t) :- learn(n, u), sys_program(n, t), t != u.
        -sys_program(n, t) :- forget(n), sys_program(n, t).
        +sys_budget(r, n) :- spare(r, n).
        +log(cat(n, ": ", why)) :- sys_refused(fact sys_program(n, _), why).
        +log(cat("noted ", what)) :- sys_noted(_, what).
    }
    do warn(room: text, n: int) once { }
)reeve";

reeve::Val txt(std::string s) { return reeve::Val::of_text(std::move(s)); }
// What its actions come to: "warn hall 1", "cancel 1".
std::string acts_of(const Bodies::Out& out)
{
    std::string r;
    for (const auto& m: out) {
        const auto f = must(reeve::read_from_body(m.bytes));
        if (const auto* t = std::get_if<reeve::TryMessage>(&f)) {
            r += t->action;
            for (const auto& a: t->args) r += " " + must(reeve::show(a));
            r += "\n";
        }
        if (const auto* c = std::get_if<reeve::CancelMessage>(&f)) r += std::format("cancel {}\n", c->id);
    }
    return r;
}

}

TEST_CASE("reeve actors: rules that come as texts", "[reeve][deem][texts]")
{
    Bodies on(std::string(Learns) + "}");
    MapShelf shelf;
    auto b = std::make_unique<reeve::ActorBody>(on.bench, std::string(Id));
    must(b->open(shelf));
    // After each entry it is closed and opened: what came as a text is read again.
    const auto take = [&](const std::string& event, std::vector<reeve::Val> args) {
        auto out = must(on.take(*b, event, std::move(args)));
        must(b->write(shelf));
        b->done(true);
        b = std::make_unique<reeve::ActorBody>(on.bench, std::string(Id));
        must(b->open(shelf));
        CHECK(must(b->differs()) == "");
        return out;
    };
    const auto learn = [&](const std::string& name, const std::string& text) { return take("learn", {txt(name), txt(text)}); };
    const auto learnt = [&](const std::string& name, const std::string& text) {
        const auto out = learn(name, text);
        CHECK(lost_of(out) == "");
        return acts_of(out);
    };
    CHECK(acts_of(take("told", {txt("hall")})) == "");
    // It acts on what was there before it, wishes changes of the actor's states, and its timers and gaps are the actor's.
    CHECK(learnt("w", "warn(r, 1) :- +known(r).\nknown(r) :- hot(r).\n+bell(t + 1000, 7) :- told(_), now(t).\n+log(\"rang\") :- bell(_, _).\n+!cold(r) :- told(r).") == "warn hall 1\n");
    CHECK(acts_of(take("told", {txt("barn")})) == "warn barn 1\n");
    CHECK(all(*b).contains("not_cold: barn\n"));
    CHECK(b->wake() == on.now + 1000);
    on.now += 1000;
    must(on.give(*b, {}, true));
    CHECK(all(*b).contains("log: rang\n"));
    // An order is taken back by what no rule of the module names.
    CHECK(learnt("c", "-warn(r, _) :- left(r).") == "");
    CHECK(acts_of(take("left", {txt("hall")})) == "cancel 1\n");
    CHECK(learnt("c", "-warn(_, _) :- left(_).\n-warn(_, _) :- forget(\"all\").\n.decl old(n: text, t: instant)\nold(n, t + 60000) :- dated sys_program(n, _, t, _).\n+log(cat(n, \" is old\")) :- old(n, t), now(t).") == "");
    CHECK(acts_of(take("left", {txt("barn")})) == "cancel 2\n");
    CHECK(learnt("d", "-warn(_, _) :- left(_).") == "");
    // Another text under the name, and none.
    take("told", {txt("hall")});
    CHECK(learnt("w", "warn(r, 2) :- +aware(r).\naware(r) :- hot(r).") == "warn hall 2\n");
    take("forget", {txt("w")});
    CHECK(acts_of(take("told", {txt("attic")})) == "");
    // A refused one changes nothing. The rules hear of it, and whoever looks after the actors.
    const auto no = [&](const std::string& text, const std::string& why) {
        INFO(text);
        const auto out = learn("bad", text);
        CHECK(lost_of(out) == "sys_program(bad): {bad}:" + why + "\n");
        CHECK(all(*b).contains("log: bad: {bad}:" + why + "\n"));
        CHECK(acts_of(out) == "");
    };
    no("warn(r, 1) :- hott(r).", "1:15: there is no relation `hott` (is `hot` meant?)");
    no("warn(r, 1) :-\n  hot(r, 2).", "2:3: `hot` has 1 columns, 2 given");
    no("warn(r, 1) :- reeve_memo(r, _).", "1:15: there is no relation `reeve_memo` (a relation is a parameter of the rules, or stands at a rule's beginning)");
    no("hot(r) :- told(r).", "1:1: `hot` is a state: write `+hot(..)`");
    no(".comp C(on(r: text)) { .decl y(r: text) y(z) :- on(r). }\n.init c = C(hot)", "1:43: variable z in the head is not grounded");
    no(".decl act(r: text) action\nact(r) :- told(r).", "1:7: `act` is declared as an action, and an actor's are its functions (`do act(..) once { .. }`)");
    no("+warn(r, 1) :- told(r).", "1:1: `warn` is an action: it is ordered by `warn(..) :- ..`");
    no("-warn(r) :- told(r).", "1:1: `warn` has 2 columns, 1 given");
    no("reply(r) :- told(r).", "1:1: `reply` belongs to a handler (`on event(..) { .. }` gives the answer, and may refuse the message)");
    no("+not_cold(r) :- told(r).", "1:1: `not_cold` is a table of the handlers (a rule asks by `!cold(..)` and says it by `+!cold(..)`)");
    no(".use time\nwarn(r, 1) :- +hot(r).", "1:1: the library has no text 'time'; it has none");
    CHECK(lost_of(learn("bad", "warn(r, 1) :- hot(r).")).contains("nothing in the rule says when"));
    CHECK(lost_of(learn("bad", "warn(r, 1) :- +hot(r")).starts_with("sys_program(bad): {bad}:1:"));
    CHECK(lost_of(learn("bad", "warn(r, \"x\") :- +hot(r).")).starts_with("sys_program(bad): {bad}:1:"));
    CHECK(lost_of(learn("bad", "warn(r, n) :- +hot(r).")).starts_with("sys_program(bad): {bad}:1:"));
    CHECK(lost_of(learn("bad", "")).contains("there is no rule in it"));
    // Budgets, of what a text declares too.
    learn("far", ".decl far(a: text, b: text)\nfar(a, b) :- hot(a), hot(b).\nfar(a, c) :- far(a, b), far(b, c).\n+log(cat(\"cut \", r)) :- sys_unfinished(_, r, _).");
    CHECK(lost_of(take("spare", {txt("far"), whole(1)})) == "");
    CHECK(lost_of(take("spare", {txt("far"), whole(0)})) == "sys_budget(far): a budget is a number of levels, 1 or more, not 0\n");
    CHECK(lost_of(take("spare", {txt("nowhere"), whole(1)})) == "sys_budget(nowhere): a budget is for a relation that rules derive, and 'nowhere' is not declared\n");
}

TEST_CASE("reeve actors: a budget that is refused is told of, whatever the rules name", "[reeve][deem][texts]")
{
    Bodies on("module m; pub actor a { event go(n: int); rules { .decl d(n: int) d(n) :- go(n). +sys_budget(\"d\", n) :- go(n). } }");
    reeve::ActorBody b(on.bench, std::string(Id));
    must(b.begin());
    CHECK(lost_of(must(on.take(b, "go", {whole(1)}))) == "");
    const auto out = must(on.take(b, "go", {whole(-1)}));
    CHECK(lost_of(out) == "sys_budget(d): a budget is a number of levels, 1 or more, not -1\n");
    const auto m = must(reeve::read_from_body(out[0].bytes));
    CHECK(must(reeve::show(std::get<reeve::LostMessage>(m).args[1])) == "-1");
}

TEST_CASE("reeve actors: a machine does not point into texts that it has not", "[reeve][deem][texts]")
{
    const auto library = library_with({{"words", "// Which.\n.comp Say<T>(on(x: T)) {\n    .decl say(x: T, n: number) key x\n    say(x, 1) :- on(x).\n}\n"}});
    const auto p = must(parse_datalog(".use words\n.decl e(n: symbol) event\n.init w = words.Say<symbol>(e)", "p.dl", nullptr, &library));
    size_t of_library = 0;
    for (const auto& r: p.rels) of_library += r.loc.text != 0;
    CHECK(of_library > 0);
    circuit::Machine m;
    must(m.declare(p));
    for (const auto& r: m.declared().rels) CHECK(r.loc.text == 0);
}

TEST_CASE("reeve actors: refusals come in one order", "[reeve][deem][texts]")
{
    Bodies on("module m; pub actor a { event go(t: text); event one(t: text); rules { +sys_program(\"z\", t) :- one(t). +sys_program(\"z\", t) :- go(t). +sys_program(\"m\", t) :- go(t). +sys_program(\"a\", t) :- go(t). } }");
    reeve::ActorBody b(on.bench, std::string(Id));
    must(b.begin());
    must(on.take(b, "one", {txt("")}));                    // so that one of them is there before
    CHECK(lost_of(must(on.take(b, "go", {txt("")}))) == "sys_program(a): {a}: there is no rule in it\nsys_program(m): {m}: there is no rule in it\nsys_program(z): {z}: there is no rule in it\n");
}

TEST_CASE("reeve actors: texts and a new version", "[reeve][deem][texts][versions]")
{
    Bodies from(std::string(Learns) + "}");
    reeve::ActorBody b(from.bench, std::string(Id));
    must(b.begin());
    const auto learn = [&](const std::string& name, const std::string& text) { CHECK(lost_of(must(from.take(b, "learn", {txt(name), txt(text)}))) == ""); };
    // `a` reads what `b` declares, and is before it by its name.
    learn("b", ".decl seen(r: text) state\n.decl soon(t: instant, r: text) timer\n+seen(r) :- told(r).\n+soon(t + 1000, r) :- told(r), now(t).\n.decl was(f: fact) state\n+was(fact told(r)) :- told(r).\n-warn(r, _) :- left(r).");
    learn("a", ".decl both(f: fact) state\n+both(fact seen(r)) :- +seen(r).\nwarn(r, 3) :- soon(_, r), both(fact seen(r)).\n.decl far(a: text, b: text)\nfar(a, b) :- seen(a), seen(b).\nfar(a, c) :- far(a, b), far(b, c).");
    must(from.take(b, "told", {txt("hall")}));
    must(from.take(b, "spare", {txt("far"), whole(5)}));
    const auto has = [](const reeve::ActorBody& of, const std::string& name) {
        size_t n = 0;
        const int at = of.machine().declared().find_rel(name);
        if (at >= 0) of.machine().rows(size_t(at), [&](auto) { n++; });
        return at < 0 ? -1 : int(n);
    };
    const auto goes = [&](const std::string& text, int64_t now, const auto& then) {
        INFO(text);
        Bodies to(text);
        auto r = over(to, b, now);
        REQUIRE(r.error == "none");
        then(to, *r.body, r.out);
    };
    goes(std::string(Learns) + "pub event more(); }", from.now, [&](Bodies& to, reeve::ActorBody& is, const Bodies::Out& out) {
        CHECK(lost_of(out) == "");
        CHECK(acts_of(out) == "");
        for (const auto& [name, n]: std::map<std::string, int>{{"sys_program", 2}, {"sys_budget", 1}, {"seen", 1}, {"both", 1}, {"soon", 1}, {"far", 1}}) {
            INFO(name);
            CHECK(has(is, name) == n);
        }
        CHECK(is.wake() == from.now + 1000);
        to.now = from.now + 1000;
        CHECK(acts_of(must(to.give(is, {}, true))) == "warn hall 3\n");
        must(to.take(is, "forget", {txt("b")}));
        must(to.take(is, "told", {txt("barn")}));
        CHECK(has(is, "seen") == 1);
    });
    // One whose text does not fit any more goes. What it declared stays, and the other one with it.
    std::string other(Learns);
    other.replace(other.find("event told(room: text)"), 22, "event told(n: int, room: text)");
    other.replace(other.find("told(r)."), 8, "told(_, r).");
    goes(other + "}", from.now, [&](Bodies&, reeve::ActorBody& is, const Bodies::Out& out) {
        const auto lost = lost_of(out);
        INFO(lost);
        CHECK(lost == "upgrade(): `was`, which the rules declare for themselves, is another one in the new version or is not in it: 1 of its rows is gone\nsys_program(b): {b}:6:6: fact told(..): 'told' has 2 columns, given 1\n");
        for (const auto& [name, n]: std::map<std::string, int>{{"sys_program", 1}, {"sys_budget", 1}, {"seen", 1}, {"both", 1}, {"soon", 1}, {"far", 1}}) {
            INFO(name);
            CHECK(has(is, name) == n);
        }
        CHECK(all(is).contains("hot: hall\n"));
    });
    // The order is taken back by another type.
    std::string rooms(Learns);
    for (const std::string_view of: {"left(room: text)", "warn(room: text"}) rooms.replace(rooms.find(of) + 11, 4, "int");
    rooms.replace(rooms.find("-hot(r)"), 7, "-hot(to_string(r))");
    must(from.take(b, "forget", {txt("a")}));
    must(from.take(b, "told", {txt("hall")}));
    goes(rooms + "}", from.now, [&](Bodies&, reeve::ActorBody&, const Bodies::Out& out) { CHECK(lost_of(out) == ""); });
    // A version whose rules take no texts.
    goes("module m; pub actor house { event told(room: text); state hot(room: text); state cold(room: text) open; state log(what: text); timer bell(at: timestamptz, n: int); }", from.now,
         [&](Bodies&, reeve::ActorBody& is, const Bodies::Out& out) {
             CHECK(lost_of(out).contains("upgrade(): `sys_program`, which the rules declare for themselves, is another one in the new version or is not in it: 1 of its rows is gone\n"));
             CHECK(has(is, "sys_program") == -1);
         });
}

// What a text has declared stays when it goes, and others rest on it, in the next version too.
TEST_CASE("reeve actors: what texts have declared, and a new version", "[reeve][deem][texts][versions]")
{
    Bodies from(std::string(Learns) + "}");
    reeve::ActorBody b(from.bench, std::string(Id));
    must(b.begin());
    const auto learn = [&](const std::string& name, const std::string& text) { CHECK(lost_of(must(from.take(b, "learn", {txt(name), txt(text)}))) == ""); };
    learn("x", ".type P = [r: text, n: int]\n.type S = One {p: P} | None {}\n.type N <: int\n.decl at(s: S, n: N) state dated\n.decl on(r: text) state open\nmay on(r) :- hot(r).\n.decl best(r: text, n: int) key r\nz: best(r, 1) :- hot(r).\n"
               ".comp C(on(r: text)) {\n.decl y(r: text)\ny(r) :- on(r).\n}\n+at($One([r, 1]), 1) :- told(r).\n+!on(r) :- told(r).");
    learn("y", "+at($One([r, 2]), 2) :- told(r).\n.init c = C(hot)\nwarn(r, n) :- told(r), at($One([r, n]), _), dated at(_, _, _, \"self\"), c.y(r), !on(r).\nk: best(r, 2) :- hot(r), told(_).");
    must(from.take(b, "told", {txt("hall")}));
    must(from.take(b, "forget", {txt("x")}));
    CHECK(acts_of(must(from.take(b, "told", {txt("hall")}))) == "warn hall 1\nwarn hall 2\n");
    const auto goes = [&](const std::string& rules) {
        INFO(rules);
        std::string text(Learns);
        text.replace(text.find("rules {"), 7, "rules {\n" + rules);
        Bodies to(text + "}");
        auto r = over(to, b, from.now);
        REQUIRE(r.error == "none");
        return lost_of(r.out) + acts_of(must(to.take(*r.body, "told", {txt("hall")})));
    };
    const std::string again = "warn hall 1\nwarn hall 2\n", gone = ", which the rules declare for themselves, is another one in the new version or is not in it: ";
    // The dates begin anew, with a version.
    CHECK(lost_of(must(from.take(b, "learn", {txt("y"), txt("+at($One([r, 2]), 2) :- told(r).\n.init c = C(hot)\nwarn(r, n) :- told(r), at($One([r, n]), _), dated at(_, _, _, _), c.y(r), !on(r).\n.decl z(n: N)\nz(n) :- at(_, n).")}))) == "");
    learn("v", "+log(by) :- told(_), dated at(_, _, _, by).");
    CHECK(goes("") == again);
    CHECK(goes(".comp D(on(r: text)) {\n.decl y(r: text)\ny(r) :- on(r).\n}") == again);
    CHECK(goes(".decl on(r: text) state open").ends_with(again));
    // The module has such names now.
    const auto p = goes(".type P = [r: text, m: int]");
    CHECK(p.contains("upgrade(): `at`" + gone + "2 of its rows are gone\n"));
    CHECK(p.contains("sys_program(y): {y}:"));
    const auto at = goes(".decl at(n: int) state");
    CHECK(at.contains("upgrade(): `at`" + gone + "2 of its rows are gone\n"));
    CHECK(at.contains("sys_program(y): {y}:"));
    CHECK(at.contains("sys_program(v): {v}:1:22: "));
}

TEST_CASE("reeve actors: a look at rules that came as texts", "[reeve][deem][texts][looks]")
{
    auto db = memory();
    db.set_library(library_with({{"words", "// Which.\n.comp Say<T>(on(x: T)) {\n    .decl say(x: T)\n    say(x) :- on(x).\n}\n"}, {"more", "// More.\n.comp Say<T>(on(x: T)) {\n    .decl say(x: T)\n    say(x) :- on(x).\n}\n"}}));
    std::string learns(Learns);
    learns.replace(learns.find("rules {"), 7, "rules {\n.use words\n.decl heard(r: text)\n.decl same(r: text)\nsame(r) :- told(r).\n.init own = words.Say<text>(same)\n");
    module(db, learns + R"reeve(}
fn why(h, f) { return value(sql select reeve_actor_why($h, $f)); }
fn would(h, f) { return value(sql select reeve_actor_would($h, $f)); }
test "why" {
    let h = house.new();
    call h.told("hall");
    call h.learn("w: x", "// Hot.\n  warm(r) :- hot(r).\n.decl warm(r: text)");
    assert(why(h, "warm(\"hall\")") == "warm(\"hall\")  by \"w: x\", line 2: warm(r) :- hot(r).\n  hot(\"hall\")  given\n", why(h, "warm(\"hall\")"));
    call h.learn("s", ".use words\n.init s = words.Say<text>(hot)");
    let w = why(h, "s.say(\"hall\")");
    assert(starts_with(w, "s.say(\"hall\")  by \"s\", line 2: .init s = words.Say<text>(hot) (library/words.dl, line 4)\n"), w);
    call h.learn("w}y", "// One.\n// Two.\n// Three.\ntwo(r) :- hot(r).\n.decl two(r: text)");
    call h.learn("w", "// One.\n// Two.\none(r) :- hot(r).\n.decl one(r: text)");
    for of in @[@["warm", "\"w: x\", line 2"], @["s.say", "\"s\", line 2"], @["one", "\"w\", line 3"], @["two", "\"w}y\", line 4"]] {
        let t = why(h, of[0] || "(\"hall\")");
        assert(strpos(t, "by " || of[1] || ": ") > 0, t);
    }
    let n = why(h, "warm(\"barn\")");
    assert(strpos(n, "by \"w: x\", line 2: warm(r) :- hot(r).  lacks one condition") > 0, n);
    // The module has no other text of the library, whatever the server has.
    let t = would(h, "learn(\"w: x\", \"warn(r, 1) :- \")");
    assert(starts_with(t.problems[0], "{w: x}:1:") and strpos(substr(t.problems[0], 5), "{w: x}") == 0, t);
    let m = would(h, "learn(\"m\", \".use more .init s = more.Say<text>(hot)\")");
    assert(m.problems == @["{m}:1:1: the library has no text 'more'; it has words"], m);
}
test "would" {
    let h = house.new();
    call h.told("hall");
    let w = would(h, "learn(\"w\", \"warn(r, 1) :- hot(r), now(_).\")");
    assert(w.does == @[@{action: "warn", args: @["hall", 1]}] and w.problems == @[], w);
    assert(w.came == @["sys_program(\"w\", \"warn(r, 1) :- hot(r), now(_).\")"], w);
    let b = would(h, "learn(\"w\", \"warn(r, 1) :- hott(r).\")");
    assert(b.problems == @["{w}:1:15: there is no relation `hott` (is `hot` meant?)"] and b.does == @[], b);
    call h.told("barn");
    assert(would(h, "told(\"attic\")").does == @[], "nothing was learnt");
}
)reeve");
    CHECK(failed(db) == "");
}

// What the actor has for itself is not told of a step, and the rules' own names are.
TEST_CASE("reeve actors: what the machine tells of its steps", "[reeve][deem]")
{
    auto db = memory();
    module(db, R"reeve(
module m;
pub actor a {
    pub event go(n: int);
    pub event look();
    state s(n: int);
    state seen(what: text);
    rules {
        +s(n) :- go(n).
        +s(n + 1) :- +s(n), n < 5.
        .decl next(n: int, m: int)
        next(n, m) :- s(n), s(m), m = n + 1.
        next(n, m) :- next(n, k), next(k, m).
        +seen(name) :- sys_changed(_, name, _, _).
        +seen(cat("rounds of ", name)) :- sys_rounds(_, name, _).
        -act(1) :- go(0).
        act(n) :- +s(n), n < 2.
        +sys_suppose(fact look(), fact go(0), 1000) :- look().
        +seen(cat("would act ", to_string(n))) :- sys_would(_, fact act(n)).
        +seen(cat("in all ", to_string(n))) :- sys_supposed(_, _), n = count : { sys_would(_, _) }.
        +seen(how) :- sys_supposed(fact look(), how).
    }
    on go(n) { let i = next_id(); }
    do act(n: int) once { }
    pub fn all() { return rows(sql select what from seen order by what); }
    pub fn has(what: text) { return exists(sql select from seen s where s.what = $what); }
    pub fn own() { return count(sql select * from seen where what like '%reeve%'); }
}
test "steps" {
    let x = a.new();
    call x.go(1);
    pass("0 seconds");
    call x.look();
    call x.go(0);                              // the rules take an order back
    pass("0 seconds");
    let all = ask x.all();
    assert(ask x.own() == 0, all);
    assert(ask x.has("in all 1") and ask x.has("would act 0") and ask x.has("rounds of next") and ask x.has("+s"), all);
}
)reeve");
    CHECK(failed(db) == "");
}

// R1, R3: the same rules by chance in an actor and in a machine by itself, with the same events at the same times. The actor is closed and opened
// again now and then.
TEST_CASE("reeve actors: an actor's rules are those of a machine", "[reeve][deem][r1][texts]")
{
    size_t taken = 0, steps = 0, acted = 0, gaps = 0, timers = 0, rows = 0, tired = 0, opened = 0, learnt = 0, refused = 0;
    for (uint64_t seed = 1; seed <= 150; seed++) {
        std::mt19937_64 rnd(seed);
        const auto dice = [&](int n) { return int(rnd() % uint64_t(n)); };
        const bool open = dice(2), dated = dice(2), said = dice(2), budget = dice(3) == 0, circular = dice(3) == 0, learns = dice(2);
        const auto words = [](bool a, bool b) { return std::string(a ? " open" : "") + (b ? " dated" : ""); };
        std::string rules = ".phase one\n.phase two\n.phase one\n.decl d(x: number, y: number)" + std::string(circular ? " circular" : "") + "\n.decl g(x: number, y: number) least y\n.decl k(x: number, y: number) key x\n"
                            "p0: k(x, y) :- r(x, y).\np1: k(x, y) :- s(x, y), x > 0.\n.over p1 p0\n+r(x, y) :- e(x, y).\n+s(x, y) :- f(x, y), x != 1.\ng(x, 3) :- r(x, _).\ng(x, (y + 1) % 4) :- g(z, y), r(z, x).\na(x, y) :- e(x, y), g(x, _).\n";
        if (budget) rules += ".budget d 2\n";
        // Some of the rules come as texts then, and change while it runs.
        if (learns) rules += "+sys_program(n, t) :- learn(n, t).\n-sys_program(n, t) :- learn(n, u), sys_program(n, t), t != u.\n+sys_budget(r, n) :- spare(r, n).\n-sys_budget(r, m) :- spare(r, n), sys_budget(r, m), m != n.\n";
        if (dice(4) == 0) rules += "+sys_trace(fact r(x, y), 40) :- e(x, y).\n+s(n % 4, 2) :- sys_step(_, _, _, _), n = count : { sys_step(_, _, _, _) }.\n";
        if (dice(4) == 0) rules += "+sys_suppose(fact e(x, y), fact f(y, x), 200) :- e(x, y).\n+s(n % 4, 3) :- sys_supposed(_, _), n = count : { sys_would(_, _) }.\n";
        const auto term = [&](std::set<std::string>* bound) {
            if (dice(6) == 0) return std::to_string(dice(4));
            const std::string v(1, "xyz"[dice(3)]);
            if (bound) bound->insert(v);
            return v;
        };
        std::vector<std::string> made;
        for (int i = 0; i < 12; i++) {
            std::set<std::string> bound;
            std::string body;
            const auto atom = [&](const std::string& of) { body += (body.empty() ? "" : ", ") + of + "(" + (of == "t" ? "_" : term(&bound)) + ", " + term(&bound) + ")"; };
            const int kind = dice(10);
            if (kind >= 4 || dice(2)) atom(std::array{"e", "f", "t"}[size_t(dice(8) == 0 ? 2 : dice(2))]);
            for (int n = 1 + dice(2); n > 0; n--) atom(std::array{"s", "r", "d", "g", "k", "+s", "-r", "+r"}[size_t(dice(kind < 4 ? 5 : 8))]);
            const auto value = [&] {
                if (bound.empty() || dice(6) == 0) return std::to_string(dice(4));
                const std::string v = *std::next(bound.begin(), dice(int(bound.size())));
                return dice(4) ? v : "(" + v + " + 1) % 4";
            };
            if (dice(3) == 0) body += std::string(", ") + (dice(2) ? "!" : "") + std::array{"s", "r", "d"}[size_t(dice(3))] + "(" + value() + ", " + value() + ")";
            if (dated && dice(5) == 0) body += ", dated r(" + value() + ", _, " + (dice(2) ? "\"self\"" : "\"world\"") + ")";
            const std::string args = "(" + value() + ", " + value() + ")";
            std::string head = kind < 2 ? "d" + args : kind < 4 ? "g" + args : kind == 4 ? "t(n + " + std::to_string(1 + dice(9)) + ", " + value() + ")" : kind < 6 ? "a" + args : (dice(3) == 0 ? "-" : "+") + std::string(dice(2) ? "s" : "r") + args;
            if (kind == 4) head = "+" + head, body += ", now(n)";
            if (kind >= 6 && open && dice(3) == 0) head = "+!s" + args;
            made.push_back((dice(3) == 0 ? ".phase two\n" : ".phase one\n") + head + " :- " + body + ".\n");
        }
        // Which of them a machine takes.
        const std::string decls = ".decl e(x: number, y: number) event" + std::string(said ? " said" : "") + "\n.decl f(x: number, y: number) event\n.decl s(x: number, y: number) state" + words(open, false) + "\n.decl r(x: number, y: number) state" +
                                  words(false, dated) + "\n.decl t(at: number, y: number) timer\n.decl a(x: number, y: number) action\n.decl learn(n: symbol, t: symbol) event\n.decl spare(r: symbol, n: number) event\n";
        const auto machine_of = [&](const std::string& text) -> std::unique_ptr<circuit::Machine> {
            const auto p = parse_datalog(decls + text);
            if (!p) return nullptr;
            auto m = std::make_unique<circuit::Machine>();
            m->set_reader([](std::string_view text, const std::string& file, const ee::Program& declared) -> Expected<ee::Program> { return parse_datalog(text, file, &declared); });
            if (!m->declare(*p)) return nullptr;
            for (const auto& r: p->rules) if (!m->add(r, "t.dl")) return nullptr;
            return m;
        };
        std::string text = rules;
        REQUIRE(machine_of(text));
        std::vector<std::string> texts;
        for (const auto& r: made) {
            if (learns && dice(2)) {
                if (texts.empty() || dice(2)) texts.emplace_back();
                texts.back() += r;
            }
            else if (machine_of(text + r)) text += r, taken++;
        }
        INFO("seed " << seed << "\n" << decls << text);
        const auto twin = machine_of(text);
        Bodies on("module m; pub actor a { pub event e(x: bigint, y: bigint)" + std::string(said ? " said" : "") + "; pub event f(x: bigint, y: bigint); state s(x: bigint, y: bigint)" + words(open, false) + "; state r(x: bigint, y: bigint)" +
                  words(false, dated) + "; timer t(at: timestamptz, y: bigint); pub event learn(n: text, t: text); pub event spare(r: text, n: bigint);\nrules {\n" + text + "}\ndo a(x: bigint, y: bigint) once { } }");
        const std::string id = "00000000-0000-0001-0000-000000000001";
        MapShelf shelf;
        auto own = std::make_unique<reeve::ActorBody>(on.bench, id);
        CHECK_FALSE(must(own->open(shelf)));
        size_t orders = 0, no = 0, lost = 0;
        const auto same = [&] {
            const auto& m = own->machine();
            for (const std::string name: {"s", "r", "t", "d", "g", "k"}) {
                INFO(name);
                std::set<std::vector<int64_t>> all[4];
                size_t i = 0;
                for (const auto* x: {&m, static_cast<const circuit::Machine*>(twin.get())}) {
                    const auto r = size_t(x->declared().find_rel(name));
                    const auto to = [&](auto& into) { return [&into](std::span<const flow::Word> row) { std::vector<int64_t> v; for (const auto w: row) v.push_back(flow::int_of_word(w)); into.insert(v); }; };
                    x->rows(r, to(all[i++]));
                    if (name != "t") x->gap(r, to(all[i]));
                    i++;
                }
                REQUIRE(all[0] == all[2]);
                REQUIRE(all[1] == all[3]);
                rows += all[0].size();
                gaps += all[1].size();
                timers += name == "t" ? all[0].size() : 0;
            }
            size_t n = 0;
            own->machine().rows(own->kind().ledger, [&](auto) { n++; });
            REQUIRE(n == orders);
            REQUIRE(lost == no);
            for (const std::string name: {"sys_program", "sys_budget"}) {
                if (!learns) continue;
                size_t has[2]{};
                own->machine().rows(size_t(own->machine().declared().find_rel(name)), [&](auto) { has[0]++; });
                twin->rows(size_t(twin->declared().find_rel(name)), [&](auto) { has[1]++; });
                REQUIRE(has[0] == has[1]);
                learnt += has[0];
            }
        };
        const auto rest = [&](int64_t now) {
            do {
                must(twin->step(now));
                twin->actions([&](size_t, auto) { orders++; });
                if (learns) twin->rows(size_t(twin->declared().find_rel("sys_refused")), [&](auto row) { no += twin->symbols().text(twin->circuit().records().field(row[0], 0)->word) != "g"; });     // of g: what is left out of a least
                steps++;
            } while (twin->waiting());
        };
        rest(on.now);
        bool restless = false;                          // rules that wake each other for ever
        const auto went = [&](const auto& r) {
            if (!r && !sql_message(r.error()).contains("has not come to rest")) FAIL(sql_message(r.error()));
            restless = !r;
            if (r) for (const auto& m: *r) lost += std::holds_alternative<reeve::LostMessage>(must(reeve::read_from_body(m.bytes)));
            return bool(r);
        };
        for (int entry = 0; entry < 12 && !restless; entry++) {
            const int64_t at = on.now + dice(6);
            while (own->wake() && *own->wake() <= at) {
                on.now = *own->wake();
                if (!went(on.give(*own, {}, true))) break;
                rest(on.now);
                same();
            }
            if (restless) break;
            on.now = at;
            const bool learn = learns && !texts.empty() && dice(3) == 0, spare = learns && !learn && dice(8) == 0;
            const std::string event = learn ? "learn" : spare ? "spare" : dice(2) ? "e" : "f", name(1, learn ? "mn"[dice(2)] : "dgk"[dice(3)]);
            const int64_t x = dice(4), y = dice(4);
            const std::string& come = learn ? texts[size_t(dice(int(texts.size())))] : name;
            if (!went(on.take(*own, event, {learn || spare ? txt(name) : whole(x), learn ? txt(come) : whole(y)}))) break;
            const flow::Word row[] = {learn || spare ? twin->symbols().intern(name) : flow::word_of_int(x), learn ? twin->symbols().intern(come) : flow::word_of_int(y)};
            must(twin->change(size_t(twin->declared().find_rel(event)), row, 1));
            rest(at);
            same();
            if (dice(3) == 0) {
                must(own->write(shelf));
                own->done(true);
                own = std::make_unique<reeve::ActorBody>(on.bench, id);
                CHECK(must(own->open(shelf)));
                CHECK(must(own->differs()) == "");
                same();
                opened++;
            }
        }
        acted += orders;
        tired += restless;
        refused += no;
    }
    CAPTURE(taken, steps, acted, gaps, timers, rows, tired, opened, learnt, refused);
    CHECK(taken > 700);
    CHECK(learnt > 300);
    CHECK(refused > 30);
    CHECK(acted > 100);
    CHECK(gaps > 300);
    CHECK(timers > 30);
    CHECK(tired < 50);
    CHECK(rows > 10'000);
}
