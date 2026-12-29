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

// SV5 (docs/reeve-services-design.md): a module as a service, of another database in the same process. The laws: a module's function gives
// the same as a service and over SQL (V6), and a program does the same with it as with any service (V1 - V5).

#include "../../dsl-engine/sql/lib/catalog/interface.hpp"
#include "../../dsl-engine/sql/lib/reeve/actor_message.hpp"
#include "../../dsl-engine/sql/lib/reeve/wire.hpp"

#include <memoria/core/tools/sha256.hpp>
#include <memoria/core/tools/writ_documents.hpp>
#include <memoria/sql/actors.hpp>
#include <memoria/sql/database.hpp>
#include <memoria/sql/errors.hpp>
#include <memoria/sql/module_service.hpp>
#include <memoria/sql/service_peer.hpp>
#include <memoria/sql/value.hpp>

#include <logos/writ/typed_array.hpp>

#include <catch2/catch_test_macros.hpp>

#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <iterator>
#include <optional>
#include <string>
#include <vector>

#include <unistd.h>

using namespace memoria;
using namespace memoria::sql;
namespace fs = std::filesystem;

namespace {

using Bytes = std::vector<uint8_t>;

void exec(Database& db, std::string_view sql)
{
    auto r = db.exec(sql);
    if (!r) FAIL(std::string(sql) + ": " + to_string(r.error()) + "\n" + sql_detail(r.error()) + "\n" + sql_hint(r.error()));
}
std::string rows(Database& db, std::string_view sql)
{
    auto st = db.prepare(sql);
    if (!st) return sqlstate(st.error()) + " " + sql_message(st.error());
    std::string r;
    while (true) {
        auto more = st->step();
        if (!more) return sqlstate(more.error()) + " " + sql_message(more.error());
        if (!*more) return r;
        if (!r.empty()) r += '\n';
        for (size_t i = 0; i < st->column_count(); i++) r += (i ? "|" : "") + format(st->column(i)).value_or("NULL");
    }
}
std::string wrong(Database& db, std::string_view sql)
{
    auto r = db.exec(sql);
    return r ? "no error" : sqlstate(r.error()) + " " + sql_message(r.error()) + " " + sql_detail(r.error());
}
void module(Database& db, const std::string& text) { exec(db, "create or replace module as $reeve$" + text + "$reeve$"); }

// The modules of a database, as the services of another one.
struct Shown {
    Database& db;                             // a session of whose role the calls are
    int described{}, called{}, changed{};
    std::vector<std::string> begun;
    std::function<void()> before;             // a call
    bool late{};                              // a caller of a stream hears of a change from it, as over a network
};
class ModulePeer: public ServicePeer {
public:
    explicit ModulePeer(Shown& of): of_(of) {}
    Expected<Bytes> describe(std::string_view interface, const ServiceCaller&) override
    {
        of_.described++;
        auto r = describe_module(of_.db, interface);
        if (!r) return service_unavailable(sql_message(r.error()));
        return r;
    }
    Expected<std::optional<ServiceReply>> call(const ServiceTo& to, const Digest& digest, std::span<const uint8_t> command, const ServiceCaller&) override
    {
        LOGOS_TRY(auto r, answer(to, digest, command));
        if (!r) return std::optional<ServiceReply>();
        CHECK(!r->streams);
        return std::optional(ServiceReply{std::move(r->reply), {}});
    }
    struct Stream: ServiceStream {
        ModuleAnswer from;
        size_t at{};
        Expected<std::optional<Bytes>> next(const ServiceCaller&) override
        {
            if (at == from.rows.size()) return std::optional<Bytes>();
            const auto m = from.rows[at++];
            return std::optional(Bytes(m.begin(), m.end()));
        }
        bool ready() const override { return true; }
        Bytes reply() override { return from.reply; }
    };
    struct Changed: ServiceStream {
        Expected<std::optional<Bytes>> next(const ServiceCaller&) override { return std::optional<Bytes>(); }
        bool changed() const override { return true; }
        bool ready() const override { return true; }
        Bytes reply() override { return {}; }
    };
    Expected<std::shared_ptr<ServiceStream>> open(const ServiceTo& to, const Digest& digest, std::span<const uint8_t> command, std::vector<ServiceMessages> inputs,
                                                  size_t outputs, const ServiceCaller&) override
    {
        CHECK(inputs.empty());
        CHECK(outputs == 1);
        LOGOS_TRY(auto r, answer(to, digest, command));
        if (!r && of_.late) return std::make_shared<Changed>();
        if (!r) return std::shared_ptr<ServiceStream>();
        CHECK(r->streams);
        auto s = std::make_shared<Stream>();
        s->from = std::move(*r);
        return s;
    }

private:
    Shown& of_;
    Expected<std::optional<ModuleAnswer>> answer(const ServiceTo& to, const Digest& digest, std::span<const uint8_t> command)
    {
        of_.called++;
        if (of_.before) std::exchange(of_.before, {})();
        CHECK(!to.by);                            // a module's objects are actors, of no session
        const auto actor = to.object ? std::span<const uint8_t>(*to.object) : std::span<const uint8_t>();
        ModuleCall c{to.interface, actor, digest, command, [&](std::string_view m) { of_.begun.emplace_back(m); }};
        auto r = call_module(of_.db, c);
        if (!r) return service_unavailable(sql_message(r.error()));
        if (!*r) of_.changed++;
        return r;
    }
};

const std::string Interface = "memory.shop";
Database open_db()
{
    auto db = Database::open();
    REQUIRE(db);
    return std::move(*db);
}
// One that has the module `shop` of the other as the service `shop`.
Database caller_of(Shown& of)
{
    auto db = open_db();
    db.set_service_peers([&of](const ServiceTarget&) -> Expected<std::shared_ptr<ServicePeer>> { return std::make_shared<ModulePeer>(of); });
    exec(db, "create server shop foreign data wrapper hrpc options (interface '" + Interface + "', address 'h2://shop.example:443'); create table kept(v jsonb)");
    return db;
}
// What an expression gives in a task of the other database; an error as `kind: message`, with its data, and whether it says so.
std::string value(Database& db, const std::string& expr)
{
    exec(db, "delete from kept");
    const auto said = wrong(db, "do $reeve$ use service shop; let v = null; try { let x = " + expr + "; v = @{v: $x}; } catch e { v = @{e: \"${e.kind}: ${e.message}\", d: ${e.data}, h: ${e.hint}, t: ${e.detail}}; } "
                                "sql insert into kept values ($v); $reeve$ language reeve");
    return said == "no error" ? rows(db, "select coalesce(v->'v', case when v ? 'e' then v->'e' || case when v->'d' = 'null' then '\"\"' else '[]'::jsonb || (v->'d') end end) from kept") : said;
}

const std::string Shop = R"(
module shop;

pub schema Item { sku: text, qty: int, price: numeric, note: text? }
pub schema Order { id: bigint, who: text, at: timestamptz, items: [Item], tags: any, day: date?, key: uuid? }
pub schema Loose { a: int, .. }

pub fn add(a: int, b: int) -> int { return a + b; }
pub fn kinds(b: bool, i: int, l: bigint, f: float, t: text, y: bytes) { return @{b: $b, i: $i, l: $l, f: $f, t: $t, y: $y}; }
pub fn times(n: numeric, d: date, h: time, s: timestamp, z: timestamptz, i: interval, u: uuid) -> [text] {
    return @["${n + 0.05}", "${value(sql select $d + 1)}", "${h}", "${value(sql select $s + interval '1 hour')}", "${value(sql select extract(epoch from $z))}", "${value(sql select $i * 2)}", "${u}"];
}
pub fn sum(xs: [numeric]) -> numeric { let s = 0; for x in xs { s = s + x; } return s; }
pub fn maybe(a: int?, b: text?) -> int? { if b == null { return a; } return null; }
pub fn put(o: Order) -> Order {
    sql insert into orders values (${o.id}, ${o.who}, ${o.at}, ${o.items[0].price});
    return o;
}
pub fn any(a) { return @[$a, 5]; }
pub fn loose(a: Loose) { return a; }
pub fn list(above: int) -> [Item] { return sql select 's' || g as sku, g as qty, g * 1.5 as price, null::text as note from generate_series(1, 5) g where g > $above order by g; }
pub fn table_of(n: int) { return sql select g as a, 'x' || g as b from generate_series(1, $n) g order by g; }
pub fn refuse(n: int) { sql insert into orders values ($n, 'refused', now(), 0); fail("Bad", "no ${n}", @{n: $n, why: @["a", null]}); }
pub fn divide(a: int, b: int) -> int { return value(sql select $a / $b); }
pub fn twice(id: bigint) { sql insert into orders values ($id, 'a', now(), 1); sql insert into orders values ($id, 'b', now(), 1); }
pub task steps(n: int, stop: int?) {
    for i in 1..n {
        if i == stop { fail("Stopped", "at ${i}"); }
        sql insert into orders values ($i, 'step', now(), $i);
    }
    return n * 10;
}
pub fn total() -> bigint { return value(sql select count(*) from orders); }
fn hidden() { return 1; }
pub fn takes(r: relation) { return count(r); }
)";
void make_shop(Database& db)
{
    exec(db, "create table orders(id bigint primary key, who text, at timestamptz, price numeric)");
    module(db, Shop);
}

}

TEST_CASE("sql reeve served: a module's description", "[sql][reeve][served]")
{
    auto db = open_db();
    make_shop(db);
    CHECK(module_interfaces(db) == std::vector<std::string>{Interface});
    const auto image = describe_module(db, Interface);
    REQUIRE(image);
    const auto d = service::read_description(*image);
    REQUIRE(d);
    REQUIRE((*d)->interfaces.size() == 1);
    std::string all;
    for (const auto& m: (*d)->interfaces[0].methods) {
        all += m.name + "(";
        for (const auto& f: m.command.fields) all += (&f == &m.command.fields[0] ? "" : ", ") + f.name + ": " + (*d)->shown(f.type);
        all += ")";
        for (const auto& c: m.outputs) all += " " + c.name + " <- " + (*d)->shown(c.type);
        all += " -> " + (*d)->shown(m.result) + "\n";
        CHECK(m.command.code == service::command_code("shop::" + m.name));
    }
    CHECK(all == R"(add(a: i32, b: i32) -> i32 or the error reeve.Error
kinds(b: bool, i: i32, l: i64, f: f64, t: text, y: bytes) -> any or the error reeve.Error
times(n: text, d: text, h: text, s: text, z: text, i: text, u: text) -> [text] or the error reeve.Error
sum(xs: [text]) -> text or the error reeve.Error
maybe(a: i32?, b: text?) -> i32? or the error reeve.Error
put(o: shop.Order) -> shop.Order or the error reeve.Error
any(a: any) -> any or the error reeve.Error
loose(a: any) -> any or the error reeve.Error
list(above: i32) rows <- shop.Item -> nothing or the error reeve.Error
table_of(n: i32) -> any or the error reeve.Error
refuse(n: i32) -> any or the error reeve.Error
divide(a: i32, b: i32) -> i32 or the error reeve.Error
twice(id: i64) -> any or the error reeve.Error
steps(n: i32, stop: i32?) -> any or the error reeve.Error
total() -> i64 or the error reeve.Error
)");
    // Written again it is the same.
    const auto again = service::write_description(**d);
    REQUIRE(again);
    CHECK(*again == *image);
    CHECK(!describe_module(db, "memory.shop2"));
    CHECK(!describe_module(db, "other.shop"));
}

TEST_CASE("sql reeve served: a description is written as Logos writes it", "[sql][reeve][served]")
{
    std::ifstream in(std::string(MEMORIA_UNIT_DATA_DIR) + "/services/acme.desc", std::ios::binary);
    REQUIRE(in);
    const Bytes image(std::istreambuf_iterator<char>(in), {});
    const auto d = service::read_description(image);
    REQUIRE(d);
    const auto mine = service::write_description(**d);
    REQUIRE(mine);
    const auto read = service::read_description(*mine);
    REQUIRE(read);
    const auto shown = [](const service::Description& d) {
        std::string r;
        const auto schema = [&](const service::Schema& s) {
            r += std::format("{} {:x}", s.name, s.code);
            for (const auto& f: s.fields) r += std::format(" {}={}:{}:{}:{}", f.name, f.key, int(f.presence), d.shown(f.type), f.value.index());
            r += "\n";
        };
        for (const auto& i: d.interfaces) {
            r += i.name + "\n";
            for (const auto& m: i.methods) {
                r += m.name + " " + d.shown(m.result);
                for (const auto& c: m.inputs) r += " in " + c.name + d.shown(c.type);
                for (const auto& c: m.outputs) r += " out " + c.name + d.shown(c.type);
                schema(m.command);
                CHECK(m.command.code == service::command_code([&] { auto s = i.name; return s.replace(s.find('.'), 1, "::") + "::" + m.name; }()));
            }
        }
        for (const auto& s: d.schemas) schema(s);
        for (const auto& s: d.sums) for (const auto& v: s.variants) r += std::format("{} {} {} {:x}\n", s.name, v.name, v.schema, v.code);
        return r;
    };
    CHECK(shown(**read) == shown(**d));
}

// V6: each function by SQL and by its interface, on two databases that are the same.
TEST_CASE("sql reeve served: a function is the same over SQL and as a service", "[sql][reeve][served]")
{
    auto one = open_db(), other = open_db();
    make_shop(one);
    make_shop(other);
    Shown shown{other};
    auto db = caller_of(shown);
    const auto tables = [&] {
        const std::string All = "select id, who, at > now() - interval '1 hour', price from orders order by id";
        CHECK(rows(one, All) == rows(other, All));
    };
    const auto same = [&](const std::string& fn, const std::string& args, const std::string& document, const std::string& want = {}) {
        INFO(fn << "(" << args << ")");
        const auto by_sql = rows(one, std::format("select to_jsonb(shop.{}({}))", fn, args));
        CHECK(value(db, std::format("shop.{}(@{{{}}})", fn, document)) == (want.empty() ? by_sql : want));
        tables();
    };
    same("add", "2, 3", "a: 2, b: 3");
    same("kinds", "true, -5, 5000000000, 2.5, 'x\"\u00fc', '\\x00ff'", "b: true, i: ${-5}, l: 5000000000, f: 2.5, t: \"x\\\"\u00fc\", y: ${value(sql select '\\x00ff'::bytea)}");
    const std::string Z = "'2026-12-28 10:00:00+03'";
    same("times", "12.50, '2026-12-31', '10:20:30.5', '2026-12-28 23:30:00', " + Z + ", '1 day 02:00', 'a0eebc99-9c0b-4ef8-bb6d-6bb9bd380a11'",
         "n: \"12.50\", d: \"2026-12-31\", h: \"10:20:30.5\", s: ${value(sql select timestamp '2026-12-28 23:30:00')}, z: ${value(sql select timestamptz " + Z + ")}, i: \"1 day 02:00\", u: \"a0eebc99-9c0b-4ef8-bb6d-6bb9bd380a11\"");
    same("sum", "array[1.5, 2.25, 1e30]::numeric[]", "xs: @[\"1.5\", \"2.25\", \"1e30\"]", "\"1000000000000000000000000000003.75\"");
    same("maybe", "7, null", "a: 7, b: null");
    same("maybe", "7, 'x'", "a: 7, b: \"x\"", "null");
    same("any", "'{\"a\": [1, 2.5, null, \"x\"]}'", "a: @{a: @[1, 2.5, null, \"x\"]}");
    same("loose", "'{\"a\": 1, \"b\": {\"c\": 2}}'", "a: @{a: 1, b: @{c: 2}}");
    same("table_of", "2", "n: 2");
    same("total", "", "");
    // An order goes there and comes back; its price as a text, as numbers of SQL's go.
    const std::string Order = R"({"id": 9, "who": "ann", "at": "2026-12-28T07:00:00+00:00", "items": [{"sku": "a", "qty": 2, "price": 3.50, "note": null}], "tags": {"x": [1]}, "day": "2026-01-02", "key": null})";
    same("put", "'" + Order + "'", "o: ${row(sql select '" + Order + "'::jsonb as o).o}",
         R"({"at": "2026-12-28 07:00:00+00", "id": 9, "day": "2026-01-02", "key": null, "who": "ann", "tags": {"x": [1]}, "items": [{"qty": 2, "sku": "a", "note": null, "price": "3.50"}]})");

    // What a function fails with, and that nothing of it stays.
    const auto fails = [&](const std::string& call, const std::string& document, const std::string& want) {
        INFO(call);
        const auto by_sql = wrong(one, call);
        const auto by_service = value(db, document);
        CHECK(by_service == want);
        // The words are the same: `kind: shop.fn: message`.
        auto message = by_service.substr(by_service.find(": ", by_service.find(": ") + 2) + 2);
        message = message.substr(0, message.find("\","));
        std::erase(message, '\\');
        if (const auto at = message.find("]: "); at != std::string::npos) message = message.substr(at + 3);      // where in the command it is
        CHECK(by_sql.contains(message));
        tables();
    };
    fails("select shop.divide(7, 0)", "shop.divide(@{a: 7, b: 0})", R"(["22012: shop.divide: division by zero", ""])");
    fails("select shop.refuse(4)", "shop.refuse(@{n: 4})", R"(["Bad: shop.refuse: no 4", {"n": 4, "why": ["a", null]}])");
    fails("select shop.twice(3)", "shop.twice(@{id: 3})", R"(["23505: shop.twice: duplicate key value violates unique constraint \"orders_pkey\"", ""])");
    CHECK(rows(db, "select v->>'t' from kept") == rows(one, "select '' || 'Key (id)=(3) already exists.'"));
    fails("select shop.sum('{1,x}'::text[]::numeric[])", "shop.sum(@{xs: @[\"1\", \"x\"]})", R"(["22P02: shop.sum: xs[1]: invalid input syntax for type numeric: \"x\"", ""])");
    // A task keeps what it has committed.
    same("add", "1, 1", "a: 1, b: 1");
    exec(one, "call shop.steps(2, null)");
    CHECK(value(db, "shop.steps(@{n: 2, stop: null})") == "20");
    tables();
    exec(one, "delete from orders");
    exec(other, "delete from orders");
    fails("call shop.steps(5, 3)", "shop.steps(@{n: 5, stop: 3})", R"(["Stopped: shop.steps: at 3", ""])");
    CHECK(rows(other, "select count(*) from orders") == "2");
    // Rows come as a stream.
    CHECK(value(db, "rows(shop.list(@{above: 3}))") == rows(one, "select jsonb_agg(jsonb_build_object('sku', sku, 'qty', qty, 'price', price::text, 'note', note)) from shop.list(3)"));
    CHECK(value(db, "rows(shop.list(@{above: 9}))") == "[]");
    CHECK(shown.changed == 0);
    CHECK(shown.described == 1);
}

// Whoever may not call a function over SQL may not call it so, and does not hear of it.
TEST_CASE("sql reeve served: rights", "[sql][reeve][served]")
{
    auto other = open_db();
    make_shop(other);
    exec(other, "create role robot login; create role nobody login; revoke execute on function shop.divide(integer, integer) from public; revoke execute on procedure shop.steps(integer, integer) from public");
    auto robot = other.session();
    exec(robot, "set session authorization robot");
    Shown shown{robot};
    auto db = caller_of(shown);
    const std::string Closed = "[\"unavailable: permission denied for schema shop\", \"\"]";
    CHECK(value(db, "shop.add(@{a: 1, b: 2})") == Closed);
    exec(other, "grant usage on schema shop to robot");
    CHECK(value(db, "shop.add(@{a: 1, b: 2})") == "3");
    CHECK(value(db, "shop.divide(@{a: 4, b: 2})") == "[\"42883: the service `shop` has no method `divide`\", \"\"]");
    CHECK(value(db, "shop.total()") == "[\"42501: shop.total: permission denied for table orders\", \"\"]");      // it is run by who calls it
    exec(other, "grant execute on function shop.divide(integer, integer) to robot; grant all on orders to robot");
    CHECK(value(db, "shop.divide(@{a: 4, b: 2})") == "2");
    CHECK(value(db, "shop.total()") == "0");
    exec(other, "revoke execute on function shop.divide(integer, integer) from robot");
    CHECK(value(db, "shop.divide(@{a: 4, b: 2})") == "[\"42883: the service `shop` has no method `divide`\", \"\"]");
    // A client that does not say what it knows is told by the call.
    const auto image = describe_module(other, Interface);
    REQUIRE(image);
    const auto d = service::read_description(*image);
    REQUIRE(d);
    const auto ask = [&](const std::string& fn) {
        const auto& m = *(*d)->interface(Interface)->method(fn);
        const reeve::Wire wire(**d, "shop", m);
        auto* a = new reeve::DocO;
        const reeve::Val v = reeve::Val::of(reeve::VT::doc, a);
        auto s = std::make_shared<reeve::Shape>();
        s->names = {"a", "b"};
        a->shape = s;
        a->v = {reeve::Val::of_int(4, TypeId::int4), reeve::Val::of_int(2, TypeId::int4)};
        const auto command = wire.command(v);
        REQUIRE(command);
        const auto r = call_module(robot, {Interface, {}, {}, *command, {}});
        REQUIRE(r);
        REQUIRE(*r);
        const auto x = wire.answer((*r)->reply);
        return x ? *reeve::show(*x) : sql_detail(x.error()).substr(0, 16);
    };
    CHECK(ask("add") == "6");
    CHECK(ask("divide") == "{\"kind\": \"42501\"");
}

// By SQL, from another module and as a service: the same rights, and what ALTER FUNCTION has said of it holds.
TEST_CASE("sql reeve served: a function is the same whoever calls it", "[sql][reeve][served]")
{
    auto other = open_db();
    exec(other, "create table secret(s text); insert into secret values ('top'); create table t(n int); create role robot login");
    module(other, R"(module shop;
pub const Most = 7;
pub schema Row { s: text }
pub fn peek() { return value(sql select s from secret); }
pub fn some() { return sql select s from secret; }
pub fn list() -> [Row] { return sql select s from secret; }
pub fn who() { return value(sql select current_user || ' ' || session_user); }
pub fn mem() { return value(sql select current_setting('work_mem')); }
pub fn within() { return peek(); }
pub fn never() { return 1; }
pub task puts() { sql insert into t values (1); return value(sql select current_user); }
)");
    module(other, R"(module front;
use shop;
pub fn peek() { return shop.peek(); }
pub fn some() { let r = shop.some(); return value(sql select max(s) from $r); }
pub fn list() -> [shop.Row] { return shop.list(); }
pub fn who() { return "${shop.who()}, ${value(sql select current_user)}"; }
pub fn mem() { return "${shop.mem()}, ${value(sql select current_setting('work_mem'))}"; }
pub fn never() { return shop.never(); }
pub fn most() { return shop.Most; }
pub task puts() { return shop.puts(); }
)");
    exec(other, "grant usage on schema front to robot");
    auto robot = other.session();
    exec(robot, "set session authorization robot; set work_mem = '9MB'");
    Shown shown{robot};
    auto db = caller_of(shown);
    const auto service = [&](const std::string& fn) {
        const auto r = value(db, "shop." + fn + "(@{})");
        return r.starts_with("[\"") ? r.substr(2, r.find('"', 2) - 2) : r;
    };
    // No USAGE on the module: none of the three ways.
    CHECK(rows(robot, "select shop.never()") == "42501 permission denied for schema shop");
    CHECK(rows(robot, "select front.never()") == "42501 permission denied for schema shop");
    CHECK(rows(robot, "select front.most()") == "42501 permission denied for schema shop");
    CHECK(service("never") == "unavailable: permission denied for schema shop");
    exec(other, "grant usage on schema shop to robot; revoke execute on function shop.never() from public");
    CHECK(rows(robot, "select front.most()") == "7");
    CHECK(rows(robot, "select shop.never()") == "42501 permission denied for function never");
    CHECK(rows(robot, "select front.never()") == "42501 permission denied for function never");
    CHECK(service("never") == "42883: the service `shop` has no method `never`");
    // Asked anew for each role, and after each change, within one run too.
    module(other, "module turns; use shop; pub fn go() { let k = 0; for i in 0..3 { k = k + shop.within2(); } return k; } "
                  "pub task both() { let a = shop.within2(); sql set role other; let e = \"\"; try { shop.within2(); } catch x { e = x.message; } sql reset role; return \"${a} ${e} ${shop.within2()}\"; }");
    exec(other, "create role other; grant other to robot; grant usage on schema turns to public; grant usage on schema shop to other");
    module(other, rows(other, "select shop.module()") + "pub fn within2() { return 1; }");
    exec(other, "revoke execute on function shop.within2() from public; grant execute on function shop.within2() to robot; revoke execute on function shop.never() from public");
    CHECK(rows(robot, "select turns.go()") == "3");
    exec(robot, "create temp table told(s text); do $reeve$ use turns; let r = turns.both(); sql insert into told values ($r); $reeve$ language reeve");
    CHECK(rows(robot, "select s from told") == "1 permission denied for function within2 1");
    exec(robot, "begin; set local role other");
    CHECK(rows(robot, "select turns.go()") == "42501 permission denied for function within2");
    exec(robot, "rollback");
    CHECK(rows(robot, "select turns.go()") == "3");
    exec(other, "revoke execute on function shop.within2() from robot");
    CHECK(rows(robot, "select turns.go()") == "42501 permission denied for function within2");
    // The caller's rights and settings, if nothing is said.
    const std::string No = "42501 permission denied for table secret";
    for (const std::string fn: {"peek", "some"}) {
        INFO(fn);
        CHECK(rows(robot, "select shop." + fn + "()") == No);
        CHECK(rows(robot, "select front." + fn + "()") == No);
        CHECK(service(fn) == "42501: shop." + fn + ": permission denied for table secret");
    }
    CHECK(rows(robot, "select front.who()") == "\"robot robot, robot\"");
    CHECK(rows(robot, "select front.mem()") == "\"9MB, 9MB\"");
    // And the function's own.
    exec(other, "alter function shop.peek() security definer; alter function shop.some() security definer; alter function shop.list() security definer; "
                "alter function shop.who() security definer; alter function shop.mem() set work_mem = '5MB'");
    const std::string owner = rows(other, "select current_user");
    CHECK(rows(robot, "select shop.peek()") == "\"top\"");
    CHECK(rows(robot, "select front.peek()") == "\"top\"");
    CHECK(service("peek") == "\"top\"");
    CHECK(rows(robot, "select front.some()") == "\"top\"");         // rows that are read later
    CHECK(rows(robot, "select * from shop.list()") == "top");
    CHECK(rows(robot, "select * from front.list()") == "[{\"s\": \"top\"}]");      // a schema of another module has no columns here
    CHECK(value(db, "rows(shop.list(@{}))") == "[{\"s\": \"top\"}]");
    CHECK(rows(robot, "select shop.who()") == "\"" + owner + " robot\"");
    CHECK(rows(robot, "select front.who()") == "\"" + owner + " robot, robot\"");
    CHECK(service("who") == "\"" + owner + " robot\"");
    CHECK(rows(robot, "select shop.mem()") == "\"5MB\"");
    CHECK(rows(robot, "select front.mem()") == "\"5MB, 9MB\"");
    CHECK(service("mem") == "\"5MB\"");
    CHECK(rows(robot, "select current_user || current_setting('work_mem')") == "robot9MB");
    CHECK(rows(robot, "select shop.within()") == No);              // within a module it is code
    // An error in it gives the rights back too.
    exec(other, "drop table secret");
    CHECK(rows(robot, "select front.peek()").starts_with("42P01 "));
    CHECK(rows(robot, "select current_user || current_setting('work_mem')") == "robot9MB");
    // A task commits, so it has none of them.
    exec(other, "grant all on t to robot");
    exec(robot, "call shop.puts(); call front.puts()");
    CHECK(service("puts") == "\"robot\"");
    exec(other, "alter procedure shop.puts() security definer");
    const std::string Task = "the task `puts` has its owner's rights (SECURITY DEFINER), and a task commits, which ends them";
    CHECK(rows(robot, "call shop.puts()") == "2D000 " + Task);
    CHECK(rows(robot, "call front.puts()") == "2D000 " + Task);
    CHECK(service("puts") == "2D000: shop.puts: " + Task);
    exec(other, "alter procedure shop.puts() security invoker; alter procedure shop.puts() set work_mem = '5MB'");
    CHECK(rows(robot, "call shop.puts()") == "2D000 the task `puts` has settings of its own (SET), and a task commits, which ends them");
    CHECK(rows(other, "select count(*) from t") == "3");
}

TEST_CASE("sql reeve served: an interface as a text, and what its old clients misread", "[sql][reeve][served]")
{
    auto db = open_db();
    Database::ServerHooks hooks;
    hooks.serves_modules = true;
    db.set_server_hooks(std::move(hooks));
    const auto define = [&](const std::string& text) {
        auto st = db.prepare("create or replace module as $reeve$" + text + "$reeve$");
        REQUIRE(st);
        REQUIRE(st->step());
        std::string r;
        for (const auto& n: st->notices()) r += n.message + "\n";
        return r;
    };
    const std::string Was = "a client that was made for the module as it was will misread it: ";
    CHECK(define("module m; pub schema P { x: int, y: text? } pub fn f(p: P, n: numeric) -> [P] { return @[]; } pub actor a { pub event go(p: P); }") == "");
    CHECK(rows(db, "select x - 'digest' from reeve_interface('m') x")
          == R"({"enums": {}, "actors": {"m.a": {"go": {"error": "reeve.Error", "gives": "any", "takes": {"p": "m.P"}}}}, "module": "m", "methods": )"
             R"({"f": {"error": "reeve.Error", "gives": "nothing", "takes": {"n": "text", "p": "m.P"}, "streams_out": {"rows": "m.P"}}, )"
             R"("a_go": {"error": "reeve.Error", "gives": "nothing", "takes": {"p": "m.P", "actor": "ref m.a"}}, )"
             R"("a_new": {"error": "reeve.Error", "gives": "ref m.a", "takes": {}}}, "schemas": {"m.P": {"x": "i32", "y": "text?"}, )"
             R"("reeve.Error": {"data": "any", "hint": "text?", "kind": "text", "detail": "text?", "partly": "bool", "message": "text", "sqlstate": "text"}}, "interface": "memory.m"})");
    CHECK(rows(db, "select reeve_interface('none')") == "3F000 there is no module `none`");
    // At the end there is place for more, and what goes from there is nobody else's place.
    CHECK(define("module m; pub schema P { x: int, y: text?, z: int? } pub fn f(p: P, n: numeric, k: int?) -> [P] { return @[]; }") == "");
    CHECK(define("module m; pub schema P { x: int, y: text? } pub fn f(p: P, n: numeric) -> [P] { return @[]; }") == "");
    CHECK(define("module m; pub schema P { z: int, x: int, y: text? } pub fn f(p: P, n: numeric) -> [P] { return @[]; }")
          == Was + "the schema m.P: at place 1 was x: i32, and now there is z: i32\n");
    CHECK(define("module m; pub schema P { z: int, x: bigint, y: text? } pub fn f(n: numeric, p: P) -> [P] { return @[]; }")
          == Was + "the schema m.P: at place 2 was x: i32, and now there is x: i64\n" + Was + "the function f: at place 1 was p: m.P, and now there is n: text\n");
}

// What a server needs that gives a session to one caller after another.
TEST_CASE("sql reeve served: a session for the next caller", "[sql][reeve][served]")
{
    auto db = open_db();
    exec(db, "create role robot login; create sequence s; create table t(a int)");
    module(db, "module m; pub schema P { x: int } pub fn list() -> [P] { return sql select 1 as x; }");
    auto session = db.session();
    session.set_session(77);
    const auto first = session.settings();
    const std::string Has = "select current_setting('work_mem'), current_setting('search_path'), coalesce(current_setting('my.own', true), ''), session_user";
    const auto as_new = rows(session, Has);
    exec(session, "set work_mem = '77MB'; set search_path = m; set my.own = 'x'; prepare p as select 1; select nextval('public.s'); select pg_advisory_lock(5); set session authorization robot");
    CHECK(rows(session, Has) != as_new);
    REQUIRE(session.begin_anew(first));
    CHECK(rows(session, Has) == as_new);      // `my.own` is empty and not unknown, as after PostgreSQL's DISCARD ALL
    CHECK(rows(session, "execute p").starts_with("26000 "));
    CHECK(rows(session, "select currval('s')").starts_with("55000 "));
    CHECK(rows(db, "select pg_try_advisory_lock(5)") == "t");
    // What cannot be taken away.
    exec(session, "begin");
    CHECK(!session.begin_anew(first));
    exec(session, "rollback; listen here");
    CHECK(!session.begin_anew(first));
    exec(session, "unlisten *; create temp table mine(a int)");
    CHECK(!session.begin_anew(first));
    // What others have done since is seen by a session that has run nothing.
    auto idle = db.session();
    CHECK(idle.login_role("robot")->login);
    exec(db, "alter role robot nologin");
    REQUIRE(idle.refresh());
    CHECK(!idle.login_role("robot")->login);
    // Rows for a caller that has no stream for them: nothing is done.
    const auto image = describe_module(db, "memory.m");
    REQUIRE(image);
    const auto d = service::read_description(*image);
    REQUIRE(d);
    const reeve::Wire wire(**d, "memory.m", *(*d)->interface("memory.m")->method("list"));
    auto* none = new reeve::DocO;
    none->shape = std::make_shared<reeve::Shape>();
    const auto command = wire.command(reeve::Val::of(reeve::VT::doc, none));
    REQUIRE(command);
    ModuleCall call{"memory.m", {}, {}, *command, {}};
    CHECK((*call_module(db, call))->rows.size() == 1);
    call.takes_rows = false;
    const auto r = call_module(db, call);
    REQUIRE(!r);
    CHECK(sqlstate(r.error()) == "22023");
}

// The module becomes another one while a caller has its description.
TEST_CASE("sql reeve served: a module that changes", "[sql][reeve][served]")
{
    auto other = open_db();
    make_shop(other);
    Shown shown{other};
    auto db = caller_of(shown);
    CHECK(value(db, "shop.add(@{a: 1, b: 2})") == "3");
    CHECK(shown.described == 1);
    // What does not change what it says of itself changes nothing for the caller.
    exec(other, "create table more(a int)");
    CHECK(value(db, "shop.add(@{a: 1, b: 2})") == "3");
    CHECK(shown.described == 1);
    module(other, "module shop; pub fn add(b: int, a: int) -> int { return a * 10 + b; }");
    CHECK(value(db, "shop.add(@{a: 1, b: 2})") == "12");
    CHECK(shown.described == 2);
    CHECK(shown.changed == 1);
    // While the call is on its way.
    shown.before = [&] { module(other, "module shop; pub fn add(b: int, a: int, c: int?) -> int { return a * 10 + b; }"); };
    CHECK(value(db, "shop.add(@{a: 1, b: 2})") == "12");
    CHECK(shown.changed == 2);
    // The same with rows, whether a caller hears of it before the first one or instead of it.
    int turns = 0;
    const auto turn = [&] {
        module(other, std::format("module shop; pub fn upto(n: int) -> [Row] {{ return sql select g as a from generate_series(1, $n) g order by g; }} pub schema Row {{ a: int }} pub fn more{}() {{ }}", ++turns));
    };
    for (const bool late: {false, true}) {
        shown.late = late;
        turn();
        CHECK(value(db, "rows(shop.upto(@{n: 1}))") == R"([{"a": 1}])");
        shown.before = turn;
        const int was = shown.changed;
        CHECK(value(db, "rows(shop.upto(@{n: 2}))") == R"([{"a": 1}, {"a": 2}])");
        CHECK(shown.changed == was + 1);
        // Each time that it is asked: it is not asked for ever.
        std::function<void()> always = [&] {
            turn();
            shown.before = always;
        };
        shown.before = always;
        CHECK(value(db, "rows(shop.upto(@{n: 2}))").contains("says something else of itself each time"));
        shown.before = {};
        CHECK(value(db, "rows(shop.upto(@{n: 0}))") == "[]");
    }
    exec(other, "drop schema shop cascade");
    CHECK(value(db, "rows(shop.upto(@{n: 2}))") == "[\"unavailable: there is no interface `memory.shop` here\", \"\"]");
}

// A function that cannot write waits for no transaction of another session, over SQL and as a service.
TEST_CASE("sql reeve served: a function that only reads takes no writer", "[sql][reeve][served]")
{
    auto db = open_db();
    exec(db, "create table t(a int); insert into t values (1), (2); create sequence s;"
             "create function sql_reads() returns int language sql as 'select count(*)::int from t'; create function sql_writes() returns int language sql as 'insert into t values (9) returning a'");
    module(db, R"(
module low;
pub const Most = value(sql select max(a) from t);
pub fn put(n: int) { sql insert into t values ($n); }
pub fn see() { return value(sql select count(*) from t); }
)");
    module(db, R"(
module m; use low;
pub fn add(a: int, b: int) -> int { return a + b; }
pub fn count_all() { return value(sql select count(*) from t); }
pub fn by_other() { return helper(3); }
fn helper(n: int) { return rows(sql select a from t where a < $n); }
pub fn by_value() { let f = fn(x) { return value(sql select count(*) from t where a > $x); }; return f(1); }
pub fn by_module() { return low.see(); }
pub fn by_const() { return low.Most; }
pub fn by_sql() { return sql_reads(); }
pub fn by_query() { return value(sql select sql_reads() + 1); }
pub fn by_rules() { return rows(few(sql select a from t).small); }
rules few(t) { small(a) :- t(a), a < 2. }
pub fn tries() { try { return value(sql select 1 / (count(*) - 2) from t); } catch e { return e.kind; } }
pub fn writes() { sql delete from t where a = 9; return 1; }
pub fn writes_other() { return writes(); }
pub fn writes_value() { let f = fn() { sql delete from t where a = 9; return 2; }; return f(); }
pub fn writes_module() { low.put(9); return 3; }
pub fn writes_sql() { return sql_writes(); }
pub fn writes_query() { return value(sql select sql_writes()); }
pub fn writes_with() { return rows(sql with x as (delete from t where a = 9 returning a) select a from x); }
pub fn numbers() { return value(sql select nextval('s')); }
pub fn dynamic() { return rows(sql_text("select 1 as a")); }
)");
    // Which of them the session calls a write.
    const auto may = [&](const std::string& fn) { return db.calls_writing_function("select m." + fn + "()"); };
    for (const char* f: {"count_all", "by_other", "by_value", "by_module", "by_const", "by_sql", "by_query", "by_rules", "tries"}) {
        INFO(f);
        CHECK(!may(f));
        CHECK(rows(db, std::format("select m.{}()", f)).find(' ') != 5);          // it has run
    }
    for (const char* f: {"writes", "writes_other", "writes_value", "writes_module", "writes_sql", "writes_query", "writes_with", "numbers", "dynamic"}) {
        INFO(f);
        CHECK(may(f));
    }
    // The function that it calls becomes another one.
    exec(db, "create or replace function sql_reads() returns int language sql as 'insert into t values (9) returning a'");
    CHECK(may("by_sql"));
    CHECK(may("by_query"));
    module(db, "module low; pub const Most = 5; pub fn put(n: int) { return 1; } pub fn see() { sql insert into t values (9); return 1; }");
    CHECK(may("by_module"));
    CHECK(!may("writes_module"));
    // Another session writes, and has not ended.
    auto writer = db.session();
    exec(writer, "begin; insert into t values (100)");
    exec(db, "set lock_timeout = '200ms'");
    CHECK(rows(db, "select m.count_all(), m.add(1, 2)") == "2|3");
    // It waits: both sessions are this thread's, which the store in memory sees at once, and those in files do not.
    const auto waited = rows(db, "select m.writes()");
    INFO(waited);
    CHECK((waited.starts_with("40P01") || waited.starts_with("55P03")));
    const auto asked = [&](const std::string& fn) {
        const auto image = describe_module(db, "memory.m");
        REQUIRE(image);
        const auto d = service::read_description(*image);
        REQUIRE(d);
        const reeve::Wire wire(**d, "m", *(*d)->interface("memory.m")->method(fn));
        const auto command = wire.command({});
        REQUIRE(command);
        const auto r = call_module(db, {"memory.m", {}, {}, *command, {}});
        REQUIRE(r);
        REQUIRE(*r);
        const auto x = wire.answer((*r)->reply);
        return x ? "done" : sql_message(x.error());
    };
    CHECK(asked("count_all") == "done");
    CHECK(asked("by_rules") == "done");
    CHECK(asked("tries") == "done");
    CHECK(asked("writes") != "done");
    exec(writer, "rollback");
    CHECK(asked("writes") == "done");
}

// ---- Actors

namespace {

struct Place {
    fs::path path;
    std::shared_ptr<ActorHost> host;
    std::optional<Database> db;
    explicit Place(std::string_view name): path(fs::temp_directory_path() / std::format("memoria-served-{}-{}", name, ::getpid()))
    {
        fs::remove_all(path);
        db.emplace(open_db());
        Database::ServerHooks hooks;
        hooks.actors = [this](bool make) -> Expected<std::shared_ptr<ActorHost>> {
            if (!host && (make || ActorHost::there(path.string()))) {
                ActorHost::Settings s;
                s.shards = 2;
                s.pin = false;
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
        if (host) CHECK(host->stop());
        host.reset();
        std::error_code ec;
        fs::remove_all(path, ec);
    }
    void settle()
    {
        for (;;) {
            host->rest();
            if (!host->waiting()) return;
            auto x = host->next();
            REQUIRE(x);
            auto session = db->session();
            host->run(session, x);
        }
    }
};

const std::string Clerks = R"(
module shop;
pub actor clerk {
    pub event add(n: numeric, by: actor?);
    pub event refuse(why: text);
    pub event quiet();
    pub state total(n: numeric);
    on new(n: numeric) { sql insert into total values ($n); }
    on add(n, by) { sql update total set n = total.n + $n; reply(@{n: $n, by: $by}); }
    on refuse(why) { reject(why); }
    pub fn sum(times: int) -> numeric { return value(sql select n * $times from total); }
}
pub actor other {
    pub event add(n: numeric, by: actor?);
    pub state seen(n: numeric);
    on add(n, by) { sql insert into seen values ($n); }
    pub fn sum(times: int) -> numeric { return 0; }
}
pub fn me(a: actor) -> actor { return a; }
)";

// As a client that has a `Ref` alone.
struct ByRef {
    Database& db;
    service::DescriptionP d;
    Bytes last;                               // the bytes that the answer is, if it is some
    static Bytes octets_of(const Bytes& reply)
    {
        namespace lw = logos::writ;
        std::vector<uint64_t> words(reply.size() / 8);
        std::memcpy(words.data(), reply.data(), reply.size());
        const auto root = writ_image_root(words);
        REQUIRE(root);
        const auto v = lw::as_tinymap_ref(*root, nullptr).get(0);
        if (!lw::is_ref_of(v, lw::tc::ARRAY_U8)) return {};
        auto* a = const_cast<lw::ArrayU8*>(reinterpret_cast<const lw::ArrayU8*>(v.resolve()));
        return a->size() ? Bytes(a->slot(0), a->slot(0) + a->size()) : Bytes();
    }
    explicit ByRef(Database& of): db(of)
    {
        const auto image = describe_module(db, Interface);
        REQUIRE(image);
        const auto r = service::read_description(*image);
        REQUIRE(r);
        d = *r;
    }
    std::string operator()(const std::string& interface, const std::string& fn, std::vector<std::pair<std::string, reeve::Val>> args, std::span<const uint8_t> ref, uint64_t mark)
    {
        const auto* m = d->interface(interface)->method(fn);
        REQUIRE(m);
        const reeve::Wire wire(*d, interface, *m, [mark]() -> Expected<uint64_t> { return mark; });
        auto* a = new reeve::DocO;
        const auto v = reeve::Val::of(reeve::VT::doc, a);
        auto s = std::make_shared<reeve::Shape>();
        for (auto& [n, x]: args) {
            s->names.push_back(n);
            a->v.push_back(std::move(x));
        }
        a->shape = std::move(s);
        const auto command = wire.command(v);
        if (!command) return "not sent: " + sql_message(command.error());
        const auto r = call_module(db, {ref.empty() ? std::string_view(interface) : std::string_view(), ref, {}, *command, {}});
        if (!r) return sqlstate(r.error()) + " " + sql_message(r.error());
        REQUIRE(*r);
        last = octets_of((*r)->reply);
        const auto x = wire.answer((*r)->reply);
        if (!x) return sql_message(x.error()) + " " + sql_detail(x.error());
        const auto text = reeve::show(*x);
        REQUIRE(text);
        return *text;
    }
};

}

TEST_CASE("sql reeve served: actors by their references", "[sql][reeve][served]")
{
    Place p("actors");
    auto& db = *p.db;
    module(db, Clerks);
    ByRef ask(db);
    using reeve::Val;
    const auto text = [](const char* s) { return Val::of_text(s); };
    const auto a = ask(Interface, "clerk_new", {{"n", text("10")}}, {}, 0);
    CHECK(a.starts_with("memory.shop.clerk_new: Ok: an actor of another database"));     // only the database knows its mark
    const auto ref = ask.last;
    REQUIRE(ref.size() == 32);
    const auto of = reeve::actor_in(ref);
    REQUIRE(of);
    p.settle();
    CHECK(rows(db, "select actor, n from shop.clerk_total") == of->id + "|10");
    const auto clerk = [&](const std::string& fn, std::vector<std::pair<std::string, Val>> args) { return ask("shop.clerk", fn, std::move(args), ref, of->mark); };
    // An event is waited for, and its reply is the answer.
    CHECK(clerk("add", {{"n", text("2.5")}, {"by", reeve::actor_value(of->id)}}) == R"({"by": ")" + of->id + "\", \"n\": 2.5}");
    CHECK(clerk("sum", {{"times", Val::of_int(2, TypeId::int4)}}) == "25.0");
    CHECK(clerk("quiet", {}) == "null");
    CHECK(clerk("refuse", {{"why", text("no")}}) == R"(shop.clerk.refuse: no {"kind": "rejected", "data": null})");
    CHECK(clerk("add", {{"n", text("x")}, {"by", Val()}}).starts_with("shop.clerk.add: n: invalid input syntax for type numeric: \"x\""));
    // As a function of SQL's has it: it goes to the actor, and nobody waits.
    CHECK(ask(Interface, "clerk_add", {{"actor", reeve::actor_value(of->id)}, {"n", text("1")}, {"by", Val()}}, {}, of->mark) == "null");
    p.settle();
    CHECK(ask(Interface, "clerk_sum", {{"actor", reeve::actor_value(of->id)}, {"times", Val::of_int(1, TypeId::int4)}}, {}, of->mark) == "13.5");
    CHECK(ask(Interface, "me", {{"a", reeve::actor_value(of->id)}}, {}, of->mark) == of->id);
    // Another kind's function is not for it, whoever asks.
    CHECK(ask("shop.other", "add", {{"n", text("1")}, {"by", Val()}}, ref, of->mark).starts_with("shop.other.add: this actor is a `shop.clerk`, and `shop.other` is wanted {\"kind\": \"42809\""));
    CHECK(ask("shop.other", "sum", {{"times", Val::of_int(1, TypeId::int4)}}, ref, of->mark).contains("42809"));
    CHECK(rows(db, "select shop.other_sum('" + of->id + "', 1)") == "42809 this actor is a `shop.clerk`, and `shop.other` is wanted");
    exec(db, "select shop.other_add('" + of->id + "', 100, null)");
    p.settle();
    CHECK(rows(db, "select n from shop.clerk_total") == "13.5");
    CHECK(rows(db, "select event, why from reeve_refused").contains("this actor is a `shop.clerk`"));
    // Of another database, and of nobody.
    auto bytes = reeve::ref_of(of->id, of->mark + 1);
    CHECK(ask("shop.clerk", "quiet", {}, bytes, of->mark) == "02000 there is no such actor");
    bytes = reeve::ref_of("00000000-0000-0002-0000-000000000002", of->mark);
    CHECK(ask("shop.clerk", "quiet", {}, bytes, of->mark).contains("no such actor"));
    // The right is that of SQL's function.
    exec(db, "create role robot login; grant usage on schema shop to robot; revoke execute on function shop.clerk_quiet(uuid) from public");
    auto session = db.session();
    exec(session, "set session authorization robot");
    ByRef robot(session);
    robot.d = ask.d;
    CHECK(robot("shop.clerk", "quiet", {}, ref, of->mark).contains("42501"));
    CHECK(robot("shop.clerk", "sum", {{"times", Val::of_int(1, TypeId::int4)}}, ref, of->mark) == "13.5");
    CHECK(robot(Interface, "clerk_quiet", {{"actor", reeve::actor_value(of->id)}}, {}, of->mark).contains("42501"));
}
