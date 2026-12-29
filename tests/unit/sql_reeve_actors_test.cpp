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

#include <memoria/sql/database.hpp>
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
