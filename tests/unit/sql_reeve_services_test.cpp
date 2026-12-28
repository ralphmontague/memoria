// SV2 (docs/reeve-services-design.md): calls of services from Reeve, to a service in the same
// process. The service here reads its commands and makes its answers with the code that Logos
// generates of tests/unit/data/services/acme.logos. The laws: a program does the same with a service
// as with a stub that gives the same answers (V1); a command of Reeve's is, byte for byte, that of a
// client made by Logos (V4).

#include "data/services/acme_service.hpp"

#include "../../dsl-engine/sql/lib/catalog/interface.hpp"

#include <memoria/core/tools/writ_documents.hpp>
#include <memoria/sql/actors.hpp>
#include <memoria/sql/database.hpp>
#include <memoria/core/tools/sha256.hpp>
#include <memoria/sql/errors.hpp>
#include <memoria/sql/service_peer.hpp>
#include <memoria/sql/value.hpp>

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <random>
#include <string>
#include <vector>

#include <unistd.h>

using namespace memoria;
using namespace memoria::sql;
namespace lw = logos::writ;

namespace {

using Bytes = std::vector<uint8_t>;
using Options = std::vector<std::pair<std::string, std::string>>;

Bytes file(const std::string& name)
{
    std::ifstream in(std::string(MEMORIA_UNIT_DATA_DIR) + "/services/" + name, std::ios::binary);
    REQUIRE(in);
    return Bytes(std::istreambuf_iterator<char>(in), {});
}

using acme::service::document;
using acme::service::image;
using acme::service::must;
using acme::service::reply;

std::string text(std::string_view s) { return std::string(s); }

// The bank and the kinds of values: what it was given last is kept.
class Acme: public ServicePeer {
public:
    explicit Acme(ServiceTarget t): to(std::move(t)) {}
    ServiceTarget to;
    static inline Bytes last;
    static inline int described = 0, calls = 0;
    static inline ServiceTarget seen;
    static inline std::function<Expected<Bytes>(std::span<const uint8_t>)> instead;    // answers in its place
    static inline std::function<void()> waiting;       // while the program waits
    static inline Bytes description;                   // empty: that of acme.logos
    static inline bool strict = false;                 // it looks which one a command was made by
    static inline ServiceCaller caller;

    Expected<Bytes> describe(std::string_view interface, const ServiceCaller&) override
    {
        described++;
        seen = to;
        if (waiting) waiting();
        CHECK(interface == *option("interface"));
        return description.empty() ? file("acme.desc") : description;
    }
    Expected<std::optional<Bytes>> call(std::string_view, const Digest& digest, std::span<const uint8_t> command, const ServiceCaller& from) override
    {
        calls++;
        seen = to;
        caller = from;
        last.assign(command.begin(), command.end());
        CHECK(reinterpret_cast<uintptr_t>(command.data()) % 8 == 0);
        if (waiting) waiting();
        if (strict && digest != Sha256::hash(std::span<const uint8_t>(description.empty() ? file("acme.desc") : description))) return std::optional<Bytes>();
        if (instead) return instead(command);
        auto r = acme::service::answer(command);
        if (!r) return service_failed("no such command");
        return r;
    }

private:
    const std::string* option(std::string_view name) const
    {
        for (const auto& [n, v]: to.options) if (n == name) return &v;
        return nullptr;
    }
};

struct Reset {
    Reset()
    {
        Acme::last.clear();
        Acme::described = Acme::calls = 0;
        Acme::instead = {};
        Acme::waiting = {};
        Acme::description.clear();
        Acme::strict = false;
    }
    ~Reset()
    {
        Acme::instead = {};
        Acme::waiting = {};
    }
};

void with_peers(Database& db)
{
    db.set_service_peers([](const ServiceTarget& to) -> Expected<std::shared_ptr<ServicePeer>> { return std::make_shared<Acme>(to); });
}
Database open_db()
{
    auto db = Database::open();
    REQUIRE(db);
    with_peers(*db);
    return std::move(*db);
}
void exec(Database& db, std::string_view sql)
{
    auto r = db.exec(sql);
    if (!r) FAIL(std::string(sql) + ": " + to_string(r.error()));
}
std::string rows(Database& db, std::string_view sql)
{
    auto st = db.prepare(sql);
    if (!st) return "ERROR " + sqlstate(st.error()) + " " + sql_message(st.error());
    std::string r;
    while (true) {
        auto more = st->step();
        if (!more) return "ERROR " + sqlstate(more.error()) + " " + sql_message(more.error());
        if (!*more) return r;
        if (!r.empty()) r += '\n';
        for (size_t i = 0; i < st->column_count(); i++) r += (i ? "|" : "") + format(st->column(i)).value_or("NULL");
    }
}
// An error as a program's user sees it: its kind or state, the message, the hint.
std::string wrong(Database& db, std::string_view sql)
{
    auto r = db.exec(sql);
    if (r) return "no error";
    const auto state = sqlstate(r.error());
    std::string s = state + " " + sql_message(r.error());
    if (state == "P0001") s += " " + sql_detail(r.error());
    if (const auto h = sql_hint(r.error()); !h.empty()) s += " (" + h + ")";
    return s;
}

const std::string Servers = "create server bank foreign data wrapper hrpc options (interface 'acme.Bank', address 'h2://bank.example:443');"
                            "create server kinds foreign data wrapper hrpc options (interface 'acme.Kinds', address 'h2://bank.example:443');";

void module(Database& db, const std::string& text) { exec(db, "create or replace module as $reeve$" + text + "$reeve$"); }

// The value of an expression, by a piece that keeps it.
std::string value(Database& db, const std::string& expr)
{
    exec(db, "create table if not exists kept(v jsonb); delete from kept");
    const auto said = wrong(db, "do $reeve$ use service bank; use service kinds; let w = " + expr + "; let v = @{v: $w}; sql insert into kept values ($v); $reeve$ language reeve");
    return said == "no error" ? rows(db, "select v->'v' from kept") : said;
}

std::string hex(std::span<const uint8_t> b)
{
    std::string r;
    for (const auto x: b) r += std::format("{:02x}", x);
    return r;
}
// The command that a client made by Logos sends.
template <class Client, class Call>
Bytes by_client(Call&& call)
{
    struct Take: logos::idl::Channel {
        Bytes got;
        logos::expected<lw::WritCtr> call(const logos::idl::ObjectId&, std::span<const uint8_t> command) noexcept override
        {
            got.assign(command.begin(), command.end());
            return std::unexpected(logos::err(logos::idl::ErrCode::transport));
        }
    } take;
    Client c(take, logos::idl::ObjectId{});
    call(c);
    REQUIRE(!take.got.empty());
    return take.got;
}
void same_command(Database& db, const std::string& expr, const Bytes& want)
{
    INFO(expr);
    Acme::last.clear();
    (void)value(db, expr);
    CHECK(hex(Acme::last) == hex(want));
}

}

TEST_CASE("sql reeve services: a call and its answer", "[sql][reeve][services]")
{
    Reset r;
    auto db = open_db();
    exec(db, Servers);
    CHECK(value(db, R"(bank.pay(@{account: "ann", cents: 250}))") == R"({"Paid": {"cents": 250, "receipt": "r-ann"}})");
    CHECK(value(db, R"(bank.pay(@{account: "ann", cents: 0}))") == R"({"Later": {"days": 30}})");
    CHECK(value(db, R"(bank.balance(@{account: "ann"}))") == "30000000000");
    CHECK(value(db, "bank.close()") == "null");
    CHECK(value(db, R"(bank.order(@{order: @{id: 7, items: @[@{sku: "a", qty: 2}, @{sku: "b", qty: 1, parts: 3, note: "x"}], tags: @{k: "v"}}}))")
          == R"({"Paid": {"cents": 500, "receipt": "a/7"}})");
    CHECK(value(db, "kinds.big()") == "18446744073709551615");
    CHECK(value(db, "kinds.lists(@{xs: @[1, 2, 5000000000], names: @{add: 10}})") == "[11, 12, 5000000010]");
    CHECK(value(db, "kinds.lists(@{xs: ${value(sql select array_agg(g) from generate_series(1, 3) g)}, names: @{}, may: 9})") == "[1, 2, 3, 9]");
    // A query in a document gives its rows.
    CHECK(value(db, R"(bank.order(@{order: @{id: 8, items: ${sql select 's' || g as sku, g as qty from generate_series(1, 3) g}, tags: @{}}}))") == R"({"Paid": {"cents": 600, "receipt": "s1/8"}})");
    CHECK(value(db, "kinds.echo(@{any: @[1, @{q: ${sql select 5 as a}}]})") == R"([1, {"q": [{"a": 5}]}])");
    CHECK(value(db, "kinds.options(@{o: @{more: null}})") == R"({"who": "gu\"est", "fast": true, "more": null, "depth": -1, "ratio": 0.5})");
    CHECK(value(db, R"(kinds.options(@{o: @{more: @{a: @[1, 2.50, true, null, "x"]}, depth: 5, who: "me"}}))")
          == R"({"who": "me", "fast": true, "more": {"a": [1, 2.50, true, null, "x"]}, "depth": 5, "ratio": 0.5})");
    // The peer has what the server's options say, and is asked once what the interface is.
    CHECK(Acme::seen.server == "kinds");
    CHECK(Acme::described == 2);
    exec(db, "create user mapping for public server bank options (certificate 'all')");
    (void)value(db, "bank.close()");
    CHECK(Acme::seen.mapping == Options{{"certificate", "all"}});
    exec(db, "create user mapping for current_user server bank options (certificate 'mine')");
    (void)value(db, "bank.close()");
    CHECK(Acme::seen.mapping == Options{{"certificate", "mine"}});
}

TEST_CASE("sql reeve services: errors", "[sql][reeve][services]")
{
    Reset r;
    auto db = open_db();
    exec(db, Servers);
    // What the service refuses is the program's error, with its kind.
    CHECK(value(db, R"(bank.pay(@{account: "ann", cents: 2000}))") == R"(P0001 bank.pay: only 10.00 there {"kind": "NoMoney", "data": {"message": "only 10.00 there", "short_of": 1000}})");
    CHECK(value(db, R"(bank.pay(@{account: "closed", cents: 5}))") == R"(P0001 bank.pay: Closed {"kind": "Closed", "data": {"until": null}})");
    CHECK(value(db, R"(bank.balance(@{account: "none"}))") == R"(P0001 bank.balance: no such account {"kind": "service_error", "data": "no such account"})");
    // What does not fit is not sent.
    Acme::calls = 0;
    const auto call = [&](const std::string& f, const std::string& arg) { return value(db, f + "(" + arg + ")"); };
    CHECK(call("bank.pay", R"(@{account: "a"})") == "42703 bank.pay: cents: missing, i64 expected");
    CHECK(call("bank.pay", R"(@{account: "a", cent: 1})") == "42703 bank.pay: cents: missing, i64 expected (the document has `cent`)");
    CHECK(call("bank.pay", R"(@{account: "a", cents: 1, note: "x"})") == "42703 bank.pay: note: there is no such field (its fields: `account`, `cents`)");
    CHECK(call("bank.pay", R"(@{account: 5, cents: 1})") == "42804 bank.pay: account: an int (5), text expected (\"${x}\" is the text of a value)");
    CHECK(call("bank.pay", R"(@{account: "a", cents: 1.5})") == "42804 bank.pay: cents: a numeric (1.5), i64 expected (`x as int` rounds it)");
    CHECK(call("bank.pay", R"(@{account: "a", cents: "1"})") == "42804 bank.pay: cents: a text (\"1\"), i64 expected");
    CHECK(call("bank.pay", "5") == "42804 bank.pay: an int, a document expected (`bank.pay(@{account: ..})`)");
    CHECK(call("bank.order", R"(@{order: @{id: 1, items: @[@{sku: "a", qty: 3000000000}], tags: @{}}})") == "22003 bank.order: order.items[0].qty: 3000000000 is out of the range of i32");
    CHECK(call("bank.order", R"(@{order: @{id: 1, items: @[], tags: @{a: 1}}})") == "42804 bank.order: order.tags.a: an int (1), text expected (\"${x}\" is the text of a value)");
    CHECK(call("bank.order", R"(@{order: @{id: 1, items: @[], tags: @{}, how: @{Payd: @{}}}})") == "42703 bank.order: order.how: `acme.Outcome` has no variant `Payd` (is `Paid` meant?)");
    CHECK(call("kinds.options", "@{o: @{more: 1, fast: null}}") == "42804 kinds.options: o.fast: null, bool expected (a field that is left out has its default)");
    CHECK(call("kinds.lists", "@{xs: @[${value(sql select now())}], names: @{}}").contains("i64 expected (a time as a number is SQL's to make"));
    CHECK(call("kinds.echo", "@{any: ${value(sql select 1234567890123456789012.5)}}").starts_with("22003 kinds.echo: any: 1234567890123456789012.5 has more digits"));
    CHECK(call("bank.payy", "@{}") == "42883 the service `bank` has no method `payy` (is `pay` meant?)");
    CHECK(Acme::calls == 0);
    // Where a call cannot stand.
    CHECK(wrong(db, "begin; do $$ use service bank; bank.close(); $$ language reeve").starts_with("2D000 a task is run where a transaction goes on already"));
    exec(db, "rollback");
    CHECK(rows(db, "select e->>'message', e->>'hint' from (select reeve_try('use service bank; bank.close();')->'error' as e) x")
          == "a call of `bank.close` cannot be undone, and there is no stub of it here|`stub bank { fn close(..) { .. } }` takes its place");
    CHECK(rows(db, "select r->>'ok', r->>'value' from (select reeve_try('use service bank; stub bank { fn balance(p) { return 7; } } bank.balance(@{account: \"a\"})') as r) x") == "true|7");
    CHECK(Acme::calls == 0);
    // No service, no peer.
    exec(db, "drop server kinds");
    CHECK(value(db, "kinds.big()").starts_with("42704 there is no service `kinds`"));
    db.set_service_peers({});
    CHECK(value(db, "bank.close()") == "0A000 this program calls no services (in a module's tests a stub takes their place: `stub mail { fn send(m) { .. } }`)");
}

// V4: byte for byte the command of a client that Logos has made.
TEST_CASE("sql reeve services: a command is that of Logos's client", "[sql][reeve][services]")
{
    Reset r;
    auto db = open_db();
    exec(db, Servers);
    using acme::Bank;
    using acme::Kinds;
    same_command(db, "bank.close()", by_client<Bank>([](Bank& b) { (void)b.close(); }));
    same_command(db, "kinds.big()", by_client<Kinds>([](Kinds& k) { (void)k.big(); }));
    same_command(db, R"(bank.pay(@{cents: 250, account: "ann"}))", by_client<Bank>([](Bank& b) { (void)b.pay("ann", 250); }));
    same_command(db, R"(kinds.texts(@{s: "", own: "ünï", b: ${value(sql select '\x00ff10'::bytea)}}))", by_client<Kinds>([](Kinds& k) {
        const uint8_t b[] = {0, 255, 16};
        (void)k.texts("", "ünï", std::span(b));
    }));
    same_command(db, R"(kinds.texts(@{s: 1.50, own: "a", b: ${value(sql select ''::bytea)}}))", by_client<Kinds>([](Kinds& k) { (void)k.texts("1.50", "a", {}); }));
    same_command(db, "kinds.lists(@{xs: @[1, -2, 9223372036854775807], names: @{a: 1, b: -2}, may: null})", by_client<Kinds>([](Kinds& k) {
        auto doc = document();
        auto xs = must(logos::idl::Seq<int64_t>::make(doc));
        for (const int64_t x: {int64_t(1), int64_t(-2), INT64_MAX}) REQUIRE(xs.push_back(x));
        auto names = must(logos::idl::Dict<int64_t>::make(doc));
        REQUIRE(names.set("a", 1));
        REQUIRE(names.set("b", -2));
        (void)k.lists(xs, names, std::nullopt);
    }));
    same_command(db, R"(bank.order(@{order: @{id: 5, items: @[@{sku: "a", qty: 2, note: "n"}, @{sku: "b", qty: -1, parts: 0}], tags: @{x: "y"}, how: @{Later: @{days: 3}}}}))", by_client<Bank>([](Bank& b) {
        auto doc = document();
        auto o = must(acme::Order::make(doc));
        auto items = must(logos::idl::Seq<acme::Item>::make(doc));
        auto i = must(acme::Item::make(doc)), j = must(acme::Item::make(doc));
        REQUIRE((i.set_sku("a") && i.set_qty(2) && i.set_note("n")));
        REQUIRE((j.set_sku("b") && j.set_qty(-1) && j.set_parts(0)));
        REQUIRE((items.push_back(i) && items.push_back(j)));
        auto tags = must(logos::idl::Dict<std::string_view>::make(doc));
        REQUIRE(tags.set("x", "y"));
        auto later = must(acme::Later::make(doc));
        REQUIRE(later.set_days(3));
        REQUIRE((o.set_id(5) && o.set_items(items) && o.set_tags(tags) && o.set_how(acme::Outcome(later))));
        (void)b.order(o);
    }));
    // Numbers of every width, at their ends and at random.
    std::mt19937_64 rng(20261228);
    for (int k = 0; k < 40; k++) {
        const auto pick = [&]<class T>(T) {
            switch (rng() % 4) {
                case 0: return std::numeric_limits<T>::min();
                case 1: return std::numeric_limits<T>::max();
                case 2: return T(rng() % 100);
                default: return T(rng());
            }
        };
        const auto a = pick(int8_t()); const auto b = pick(int16_t()); const auto c = pick(int32_t()); const auto d = pick(int64_t());
        const auto e = pick(uint8_t()); const auto f = pick(uint16_t()); const auto g = pick(uint32_t()); const auto h = pick(uint64_t());
        const float x = float(int64_t(rng() % 2001) - 1000) / 8;
        const double y = double(int64_t(rng() % 2000001) - 1000000) / 1024;
        const bool yes = rng() % 2;
        // INT64_MIN has no literal: a text's cast.
        same_command(db, std::format("kinds.numbers(@{{a: {}, b: {}, c: {}, d: ${{value(sql select '{}'::bigint)}}, e: {}, f: {}, g: {}, h: ${{value(sql select {}::numeric)}}, x: {}, y: {}, yes: {}}})", int(a), b, c, d, int(e), f, g, h, x, y, yes),
                     by_client<Kinds>([&](Kinds& q) { (void)q.numbers(a, b, c, d, e, f, g, h, x, y, yes); }));
    }
}

// V1: the same with the service and with a stub that gives the same answers.
TEST_CASE("sql reeve services: a stub is as the service", "[sql][reeve][services]")
{
    Reset r;
    auto db = open_db();
    exec(db, Servers);
    exec(db, "create table got(n serial, v jsonb)");
    const std::string calls = R"(
        fn told(e) { return @{kind: ${e.kind}, message: ${e.message}, data: ${e.data}}; }
        pub task all() -> any {
            let r = @[];
            for a in @[@{account: "ann", cents: 250}, @{account: "ann", cents: 0}, @{account: "ann", cents: 2000}, @{account: "closed", cents: 5}, @{account: 1.50, cents: 5.0}, @{account: "x"}, @{account: "x", cents: 1, z: 1}] {
                try { r.push(bank.pay(a)); } catch e { r.push(told(e)); }
            }
            for a in @["ann", "none"] {
                try { r.push(bank.balance(@{account: $a})); } catch e { r.push(told(e)); }
            }
            r.push(bank.close());
            r.push(kinds.options(@{o: @{more: @[1, 2.5], depth: 4}}));
            r.push(kinds.big());
            return r;
        }
)";
    const std::string stubs = R"(
        stub bank {
            fn pay(p) {
                if p.cents > 1000 { fail("NoMoney", "is not told", @{message: "only 10.00 there", short_of: ${p.cents - 1000}}); }
                if p.account == "closed" { fail("Closed", "is not told", @{}); }
                if p.cents == 0 { return @{Later: @{days: 30}}; }
                return @{Paid: @{receipt: "r-${p.account}", cents: ${p.cents}}};
            }
            fn balance(p) { if p.account == "none" { fail("service_error", "is not told", "no such account"); } return len(p.account) * 10000000000; }
            fn close() { return 5; }
        }
        stub kinds { fn options(p) { return p.o; } fn big() { return value(sql select 18446744073709551615); } }
)";
    const std::string keep = "pub task keep() { let v = all(); sql insert into got(v) values ($v); }\n";
    const std::string test = "test \"same\" {" + stubs + " let a = all(); let b = value(sql select v from got); assert(a == b, \"${a}\\n${b}\"); }\n";
    exec(db, "select reeve_service('bank', true)");
    exec(db, "select reeve_service('kinds', true)");
    module(db, "module m; use service bank; use service kinds;" + calls + keep + test);
    exec(db, "call m.keep()");
    CHECK(rows(db, "select v from got")
          == R"([{"Paid": {"cents": 250, "receipt": "r-ann"}}, {"Later": {"days": 30}}, )"
             R"({"data": {"message": "only 10.00 there", "short_of": 1000}, "kind": "NoMoney", "message": "bank.pay: only 10.00 there"}, )"
             R"({"data": {"until": null}, "kind": "Closed", "message": "bank.pay: Closed"}, {"Paid": {"cents": 5, "receipt": "r-1.50"}}, )"
             R"({"data": null, "kind": "42703", "message": "bank.pay: cents: missing, i64 expected"}, {"data": null, "kind": "42703", "message": "bank.pay: z: there is no such field"}, )"
             R"(30000000000, {"data": "no such account", "kind": "service_error", "message": "bank.balance: no such account"}, null, )"
             R"({"who": "gu\"est", "fast": true, "more": [1, 2.5], "depth": 4, "ratio": 0.5}, 18446744073709551615])");
    CHECK(rows(db, "select ok, error->>'message' from m.test()") == "t|NULL");
    // What the service cannot answer is an error of the test, in an action's too.
    const auto told = [&](const std::string& stub, const std::string& call) {
        module(db, "module m2; use service bank; test \"t\" { stub bank { " + stub + " } " + call + " }");
        return rows(db, "select ok, error->>'message', error->>'hint' from m2.test()");
    };
    CHECK(told("fn pay(p) { return @{Paid: @{receipt: \"x\"}}; }", "bank.pay(@{account: \"a\", cents: 1});") == "f|bank.pay: Paid.cents: missing, i64 expected|NULL");
    CHECK(told("fn pay(p) { fail(\"Closd\", \"\"); }", "bank.pay(@{account: \"a\", cents: 1});") == "f|bank.pay: `acme.Refusal` has no variant `Closd`|is `Closed` meant?");
    CHECK(told("fn pay(p) { fail(\"NoMoney\", \"\", @{message: \"x\"}); }", "bank.pay(@{account: \"a\", cents: 1});") == "f|bank.pay: NoMoney.short_of: missing, i64 expected|NULL");
    CHECK(told("fn close() { fail(\"Closed\", \"\"); }", "bank.close();").starts_with("f|`bank.close` has no error `Closed`"));
    CHECK(told("fn balance(p) { fail(\"gone\", \"\"); }", "bank.balance(@{account: \"a\"});").starts_with("f|`bank.balance` has no error `gone`|its `Err` is text"));
    CHECK(told("fn close(p) { return p; }", "assert(bank.close() == null);") == "t|NULL|NULL");
    CHECK(told("fn close() { fail(\"unavailable\", \"away\"); }", "try { bank.close(); } catch e { assert(e.kind == \"unavailable\"); }") == "t|NULL|NULL");
}

// The answer comes from another machine: whatever is in it is an error or a value.
TEST_CASE("sql reeve services: answers that are none", "[sql][reeve][services]")
{
    Reset r;
    auto db = open_db();
    exec(db, Servers);
    const auto with = [&](const std::string& expr, std::function<lw::AnyVal(lw::WritCtr&)> make) {
        Acme::instead = [make](std::span<const uint8_t>) -> Expected<Bytes> {
            auto doc = document();
            const auto root = make(doc);
            return image(doc, root);
        };
        return value(db, expr);
    };
    const std::string Bad = R"( {"kind": "bad_answer", "data": null})";
    const auto number = [](lw::WritCtr& d) { return must(lw::make_i64_in(d.arena(), 5)); };
    CHECK(with("kinds.numbers(@{a: 1, b: 1, c: 1, d: 1, e: 1, f: 1, g: 1, h: 1, x: 1, y: 1, yes: true})", number)
          == "P0001 kinds.numbers: the answer is not what the interface says: a whole number, f64 expected" + Bad);
    CHECK(with("kinds.big()", [](lw::WritCtr& d) { return must(lw::make_i64_in(d.arena(), -5)); }) == "P0001 kinds.big: the answer is not what the interface says: a number out of the range of u64" + Bad);
    CHECK(with("kinds.big()", [](lw::WritCtr&) { return lw::AnyVal(); }) == "P0001 kinds.big: the answer is not what the interface says: nothing, u64 expected" + Bad);
    CHECK(with("bank.pay(@{account: \"a\", cents: 1})", number).contains("a whole number, acme.Outcome or the error acme.Refusal expected"));
    CHECK(with("bank.pay(@{account: \"a\", cents: 1})", [](lw::WritCtr& d) {
        auto p = must(acme::Paid::make(d));
        REQUIRE(p.set_cents(1));
        return must(logos::idl::Wire<std::expected<acme::Outcome, acme::Refusal>>::make(d.holder(), acme::Outcome(p)));
    }) == "P0001 bank.pay: the answer is not what the interface says: Ok.Paid.receipt: missing, text expected" + Bad);
    CHECK(with("kinds.echo(@{any: 1})", [](lw::WritCtr& d) { return must(lw::make_str_in(d.arena(), "a\xff")); }).contains("a text that is not UTF-8"));
    // A document whose parts stand in many places each: 2^40 values in it.
    CHECK(with("kinds.echo(@{any: 1})", [](lw::WritCtr& d) {
        auto x = must(lw::make_i64_in(d.arena(), 1));
        for (int i = 0; i < 40; i++) {
            auto a = must(d.make_array(2));
            REQUIRE((a.push_back(x) && a.push_back(x)));
            x = a.to_anyval();
        }
        return x;
    }).contains("one part of it stands in too many places"));
    // A long name over many values: the way to them is told, cut, and only when something is wrong there.
    const std::string name(1 << 20, 'n');
    const auto long_way = [&](bool good) {
        return [&, good](lw::WritCtr& d) {
            auto a = must(d.make_array(100'000));
            for (int i = 0; i < 100'000; i++) REQUIRE(a.push_back(i < 99'999 || good ? must(lw::make_i64_in(d.arena(), i)) : must(lw::make_str_in(d.arena(), "\xff"))));
            auto m = must(d.make_object_map(1));
            REQUIRE(m.put(name, a.to_anyval()));
            return m.to_anyval();
        };
    };
    CHECK(with("len(kinds.echo(@{any: 1}))", long_way(true)) == "1");
    const auto cut = with("kinds.echo(@{any: 1})", long_way(false));
    CHECK(cut.contains(std::string(100, 'n') + "[99999]: a text that is not UTF-8"));
    CHECK(cut.size() < 1000);
    // What a program sends is bounded too.
    exec(db, "create table if not exists kept(v jsonb)");
    CHECK(wrong(db, "do $reeve$ use service kinds; let a = @[1]; for i in 0..40 { a = @[$a, $a]; } kinds.echo(@{any: $a}); $reeve$ language reeve") == "54000 kinds.echo: the document has more than 63 MiB");
    // Bytes that are no document, and every byte of a good one changed.
    Acme::instead = [](std::span<const uint8_t>) -> Expected<Bytes> { return Bytes(24, 0xEE); };
    CHECK(value(db, "bank.close()").starts_with("P0001 bank.close: the answer is not what the interface says"));
    Bytes good;
    {
        auto doc = document();
        auto o = must(acme::Options::make(doc));
        REQUIRE((o.set_depth(5) && o.set_who("somebody") && o.set_more(must(lw::WritCtr::make(64)).root_object())));
        good = reply(doc, o);
    }
    std::mt19937_64 rng(7);
    int values = 0;
    for (size_t i = 0; i < good.size(); i++) {
        Acme::instead = [&, i](std::span<const uint8_t>) -> Expected<Bytes> {
            Bytes b = good;
            b[i] = uint8_t(rng());
            return b;
        };
        const auto got = value(db, "kinds.options(@{o: @{more: 1}})");
        if (got.starts_with("{")) values++;
        else if (!got.contains("\"bad_answer\"")) FAIL(std::to_string(i) + ": " + got);
    }
    CHECK(values > 0);
    // An error of the way there.
    Acme::instead = [](std::span<const uint8_t>) -> Expected<Bytes> { return service_unavailable("nobody is there"); };
    CHECK(value(db, "bank.close()") == R"(P0001 nobody is there {"kind": "unavailable", "data": null})");
    Acme::instead = [](std::span<const uint8_t>) -> Expected<Bytes> { return make_error(ErrorCode::IO, "the line broke"); };
    CHECK(value(db, "bank.close()") == R"(P0001 bank.close: the line broke (h2://bank.example:443) {"kind": "no_answer", "data": null})");
    // One whose text is none, and one without end.
    using namespace std::string_literals;
    Acme::instead = [](std::span<const uint8_t>) -> Expected<Bytes> { return service_failed("a\xFF" "b\xC3(\0\xE2\x82\xAC\xED\xA0\x80\xE2\x82"s); };
    CHECK(value(db, "bank.close()").starts_with("P0001 a\uFFFDb\uFFFD(\uFFFD\u20AC\uFFFD\uFFFD\uFFFD\uFFFD\uFFFD {"));
    Acme::instead = [](std::span<const uint8_t>) -> Expected<Bytes> {
        std::string all = "x";
        while (all.size() < 1'000'000) all += "\u20AC";
        return service_no_answer(all);
    };
    const auto most = value(db, "bank.close()");
    CHECK(most.size() < 2100);
    CHECK(most.contains("\u20AC\u20AC .. {"));
}

TEST_CASE("sql reeve services: calls checked when the module is made", "[sql][reeve][services]")
{
    Reset r;
    auto db = open_db();
    exec(db, Servers);
    const auto made = [&](const std::string& call) { return wrong(db, "create or replace module as $reeve$module c; use service bank; use service kinds; pub task t(v, o) { " + call + " }$reeve$"); };
    // Not known yet: nothing is asked by a definition.
    CHECK(made("bank.pey(@{a: 1});") == "no error");
    CHECK(Acme::described == 0);
    CHECK(rows(db, "select callee, problem from reeve_calls") == "pey|NULL");
    exec(db, "select reeve_service('bank', true), reeve_service('kinds', true)");
    CHECK(rows(db, "select callee, problem from reeve_calls") == "pey|the service `bank` has no method `pey` (is `pay` meant?)");
    CHECK(made("bank.pey(@{a: 1});") == "42601 line 1:72: the service `bank` has no method `pey` (is `pay` meant?)");
    CHECK(sql_detail(db.exec("create or replace module as $reeve$module c; use service bank; pub task t() { bank.pey(); }$reeve$").error())
              .ends_with("This is by what the service said when it was asked last. `SELECT reeve_service('bank', true)` asks again."));
    const auto what = [&](const std::string& call) {
        const auto s = made(call);
        return s.starts_with("42601 line 1:") ? s.substr(s.find(": ") + 2) : s;
    };
    CHECK(what("bank.pay(@{account: \"a\"});") == "bank.pay: cents: missing, i64 expected");
    CHECK(what("bank.pay();").starts_with("bank.pay: account: missing, text expected (and 1 more)"));
    CHECK(what("bank.pay(@{account: \"a\", cents: \"1\"});") == "bank.pay: cents: a text, i64 expected");
    CHECK(what("bank.pay(@{account: \"a\", cents: 1.5});") == "bank.pay: cents: a number, i64 expected (`x as int` rounds it)");
    CHECK(what("bank.pay(@{account: 1, cents: 1});") == "bank.pay: account: a number, text expected (\"${x}\" is the text of a value)");
    CHECK(what("bank.pay(@{acount: \"a\", cents: 1, ..$o});") == "bank.pay: acount: there is no such field (is `account` meant?)");
    CHECK(what("bank.pay(1, 2);") == "`bank.pay` takes one document, 2 arguments given (`bank.pay(@{name: value})`)");
    CHECK(what("bank.pay(\"a\");") == "bank.pay: a text, a document expected");
    CHECK(what("bank.order(@{order: @{id: 1, items: @[@{sku: \"a\", qty: 5000000000}], tags: @{}}});") == "bank.order: order.items[0].qty: 5000000000 is out of the range of i32");
    CHECK(what("bank.order(@{order: @{id: 1, items: @[], tags: @{}, how: @{Paid: @{cents: 1}}}});") == "bank.order: order.how.Paid.receipt: missing, text expected");
    CHECK(what("bank.order(@{order: @{id: 1, items: @[], tags: @{}, how: @{Pay: @{}}}});").starts_with("bank.order: order.how: `acme.Outcome` has no variant `Pay`"));
    for (const auto* good: {"bank.pay(v);", "bank.pay(@{account: $v, cents: $v});", "bank.pay(@{account: \"a\", ..$o});", "bank.pay(@{account: 1.5, cents: 2.0});", "bank.close();", "bank.close(null);",
                            "bank.order(@{order: @{id: -1, items: @[@{sku: \"${v}\", qty: $v, note: null}, ..$o], tags: $o, how: null}});", "kinds.options(@{o: @{more: @{a: 1}, ratio: 1}});",
                            "kinds.lists(@{xs: @[${x * 2} for x in v], names: @{}});", "kinds.numbers(@{a: -128, b: 1, c: 1, d: 1, e: 255, f: 1, g: 1, h: 18446744073709551615, x: 1, y: -1.5, yes: true});"}) {
        CHECK(std::string(good) + made(good) == std::string(good) + "no error");
    }
    CHECK(Acme::calls == 0);
}

TEST_CASE("sql reeve services: a description is asked for once and kept", "[sql][reeve][services]")
{
    Reset r;
    const auto path = std::filesystem::temp_directory_path() / std::format("reeve-services-{}.db", ::getpid());
    for (const auto kind: {StoreKind::oltp, StoreKind::swmr}) {
        std::filesystem::remove(path);
        Acme::described = 0;
        {
            auto db = Database::open(path.string(), kind);
            REQUIRE(db);
            with_peers(*db);
            exec(*db, Servers);
            CHECK(rows(*db, "select reeve_service('bank') is null, count(*) from reeve_methods") == "t|0");
            CHECK(Acme::described == 0);
            // Nothing of the database is held while it is asked: another session writes.
            auto other = db->session();
            exec(other, "create table t(a int)");
            int wrote = 0;
            Acme::waiting = [&] { exec(other, "insert into t values (1)"); wrote++; };
            CHECK(value(*db, "bank.close()") == "null");
            CHECK(wrote == 2);                   // for the description and for the call
            CHECK(rows(*db, "select reeve_service('kinds', true)->>'interface'") == "acme.Kinds");
            CHECK(wrote == 3);
            Acme::waiting = {};
            CHECK(Acme::described == 2);
            CHECK(rows(*db, "select srvname, srvoptions from pg_foreign_server order by 1") == "bank|{interface=acme.Bank,address=h2://bank.example:443}\nkinds|{interface=acme.Kinds,address=h2://bank.example:443}");
        }
        auto db = Database::open(path.string(), kind);
        REQUIRE(db);
        with_peers(*db);
        CHECK(value(*db, "bank.close()") == "null");
        CHECK(rows(*db, "select count(distinct service), count(*) > 50 from reeve_methods") == "2|t");
        CHECK(Acme::described == 2);
        // Another address is another service.
        exec(*db, "alter server bank options (set address 'h2://other:443')");
        CHECK(rows(*db, "select reeve_service('bank') is null, reeve_service('kinds') is null") == "t|f");
        exec(*db, "alter server kinds options (add timeout '5s')");
        CHECK(rows(*db, "select reeve_service('kinds') is null") == "f");
        CHECK(wrong(*db, "alter server kinds options (set interface 'acme.Nothing'); select reeve_service('kinds', true)").starts_with("HV000 the service's description has no interface \"acme.Nothing\""));
        CHECK(wrong(*db, "begin; select reeve_service('bank', true)").starts_with("25001"));
        exec(*db, "rollback");
        CHECK(wrong(*db, "select reeve_service(srvname, true) from pg_foreign_server").starts_with("0A000 the arguments of reeve_service"));
        CHECK(wrong(*db, "select reeve_service('none')").starts_with("42704 there is no service `none`"));
    }
    std::filesystem::remove(path);
}

TEST_CASE("sql reeve services: what a service says, as relations", "[sql][reeve][services]")
{
    Reset r;
    auto db = open_db();
    exec(db, Servers + "select reeve_service('bank', true)");
    CHECK(rows(db, "select method, field, type, required, direction from reeve_methods where method in ('pay', 'close')")
          == "pay|account|text|t|in\npay|cents|i64|t|in\npay|NULL|acme.Outcome|t|out\npay|Paid|acme.Paid|f|out\npay|Paid.receipt|text|t|out\npay|Paid.cents|i64|t|out\n"
             "pay|Later|acme.Later|f|out\npay|Later.days|u16|t|out\npay|NULL|acme.Refusal|f|error\npay|NoMoney|acme.NoMoney|f|error\npay|NoMoney.message|text|t|error\n"
             "pay|NoMoney.short_of|i64|t|error\npay|Closed|acme.Closed|f|error\npay|Closed.until|i64?|f|error\nclose|NULL|nothing|t|out");
    CHECK(rows(db, "select field, type, required from reeve_methods where method = 'order' and field like 'order.items%'")
          == "order.items|[acme.Item]|t\norder.items[].sku|text|t\norder.items[].qty|i32|t\norder.items[].note|text?|f\norder.items[].parts|u8|f");
    CHECK(rows(db, "select reeve_service('bank')->'methods'->'pay'") == R"({"error": "acme.Refusal", "gives": "acme.Outcome", "takes": {"cents": "i64", "account": "text"}})");
    CHECK(rows(db, "select reeve_service('bank')->'schemas'->'acme.Item', reeve_service('bank')->'enums'->'acme.Refusal'")
          == R"({"qty": "i32", "sku": "text", "note": "text?", "parts": "u8 = 1"}|{"Closed": "acme.Closed", "NoMoney": "acme.NoMoney"})");
    // Who may not use the service is not told of it, and cannot call it.
    exec(db, "create role eve; create role ann; grant usage on foreign server bank to ann; set role eve");
    CHECK(rows(db, "select count(*) from reeve_methods") == "0");
    CHECK(wrong(db, "select reeve_service('bank')") == "42501 permission denied for foreign server bank");
    CHECK(wrong(db, "select reeve_service('bank', true)") == "42501 permission denied for foreign server bank");
    CHECK(wrong(db, "do $$ use service bank; bank.close(); $$ language reeve") == "42501 permission denied for foreign server bank");
    exec(db, "reset role; set role ann");
    CHECK(rows(db, "select count(*) > 10 from reeve_methods") == "t");
    CHECK(wrong(db, "do $$ use service bank; bank.close(); $$ language reeve") == "no error");
}

// Descriptions made by hand, with nodes that stand in many places.
struct Made {
    lw::WritCtr doc = document();
    lw::AnyVal num(int64_t n) { return must(lw::make_i64_in(doc.arena(), n)); }
    lw::AnyVal str(std::string_view s) { return must(lw::make_str_in(doc.arena(), s)); }
    lw::AnyVal map(std::initializer_list<std::pair<uint8_t, lw::AnyVal>> all)
    {
        auto m = must(doc.make_tiny_map_view(all.size()));
        for (const auto& [k, v]: all) REQUIRE(m.put(k, v));
        return m.to_anyval();
    }
    lw::AnyVal list(const std::vector<lw::AnyVal>& all)
    {
        auto a = must(doc.make_array(std::max<size_t>(all.size(), 1)));
        for (const auto& x: all) REQUIRE(a.push_back(x));
        return a.to_anyval();
    }
    lw::AnyVal field(std::string_view name, int key, std::string_view type) { return map({{0, str(name)}, {1, num(key)}, {2, num(0)}, {3, str(type)}}); }
    lw::AnyVal schema(std::string_view name, int64_t code, const std::vector<lw::AnyVal>& fields) { return map({{0, str(name)}, {1, map({{0, num(code)}, {1, list(fields)}})}}); }
    // An interface with one method, `get(x: <type>)`.
    Bytes of(std::string_view interface, std::string_view type, const std::vector<lw::AnyVal>& schemas)
    {
        const auto get = map({{0, str("get")}, {2, map({{0, num(1)}, {1, list({field("x", 0, type)})}})}, {5, str("()")}});
        return image(doc, map({{0, num(1)}, {1, list({map({{0, str(interface)}, {1, list({get})}})})}, {2, list(schemas)}}));
    }
};

// A megabyte that says very much: neither memory nor time without a bound goes into it.
TEST_CASE("sql reeve services: descriptions that grow", "[sql][reeve][services]")
{
    Reset r;
    const auto refused = [](const Bytes& b) {
        const auto d = service::read_description(b);
        return d ? std::string("read") : sql_message(d.error());
    };
    {
        Made m;
        const auto one = m.schema("a.S", 7, {m.field("a", 0, "i64")});
        CHECK(refused(m.of("a.I", "a.S", {one})) == "read");
        CHECK(refused(m.of("a.I", "a.S", std::vector(100'000, one))) == "the description of the service cannot be read: the schema `a.S` is there twice");
    }
    {
        Made m;                                  // thousands of schemas over the same fields
        std::vector<lw::AnyVal> fields, schemas;
        for (int i = 0; i < 52; i++) fields.push_back(m.field(std::format("field_{}", i), i, "logos.lang.option.Option<logos.lang.option.Option<i64>>"));
        const auto body = m.map({{0, m.num(9)}, {1, m.list(fields)}});
        for (int i = 0; i < 10'000; i++) schemas.push_back(m.map({{0, m.str(std::format("a.S{}", i))}, {1, body}}));
        CHECK(refused(m.of("a.I", "a.S1", schemas)) == "the description of the service cannot be read: one part of it stands in too many places");
    }
    {
        Made m;
        CHECK(refused(m.of("a.I", std::string(2000, 'x'), {})) == "the description of the service cannot be read: a name in it has 2000 bytes, and 1000 are the most");
    }
    // 2^40 ways through forty schemas: each is shown, not each way.
    Made m;
    std::vector<lw::AnyVal> schemas;
    for (int i = 0; i < 40; i++) {
        const auto next = i < 39 ? std::format("a.S{}", i + 1) : std::string("i64");
        schemas.push_back(m.schema(std::format("a.S{}", i), 100 + i, {m.field("a", 0, next), m.field("b", 1, next)}));
    }
    Acme::description = m.of("acme.Bank", "a.S0", schemas);
    auto db = open_db();
    exec(db, Servers + "select reeve_service('bank', true)");
    CHECK(rows(db, "select count(*) between 1000 and 1100, count(distinct length(field)) > 30 from reeve_methods") == "t|t");
    CHECK(rows(db, "select count(*) from jsonb_object_keys(reeve_service('bank')->'schemas')") == "40");
}

// The description has changed since it was kept: it is read again, and the call is made by the new one.
TEST_CASE("sql reeve services: a service that has become another one", "[sql][reeve][services]")
{
    Reset r;
    Acme::strict = true;
    auto db = open_db();
    std::string waits;
    db.set_waiting([&](bool w) { waits += w ? "(" : ")"; });
    exec(db, Servers);
    CHECK(waits.empty());
    const std::string Balance = R"(bank.balance(@{account: "a"}))";
    CHECK(value(db, Balance) == "10000000000");
    CHECK((Acme::described == 1 && Acme::calls == 1));
    CHECK(waits == "()()");
    Acme::description = file("acme.desc");
    Acme::description.resize(Acme::description.size() + 8);
    CHECK(value(db, Balance) == "10000000000");
    CHECK((Acme::described == 2 && Acme::calls == 3));
    CHECK(value(db, Balance) == "10000000000");
    CHECK((Acme::described == 2 && Acme::calls == 4));
    CHECK(waits == "()()()()()()");
    // Without the method now.
    Made m;
    Acme::description = m.of("acme.Bank", "i64", {});
    CHECK(value(db, Balance) == "42883 the service `bank` has no method `balance` (`acme.Bank` has get)");
    // With it again: a call that does not fit what is kept asks for what there is now.
    Acme::description = file("acme.desc");
    CHECK(value(db, Balance) == "10000000000");
    const int before = Acme::described;
    CHECK(value(db, "bank.balance(5)") == "42804 bank.balance: an int, a document expected (`bank.balance(@{account: ..})`)");
    CHECK(value(db, "bank.nothing()").starts_with("42883 "));
    CHECK(Acme::described == before + 2);
    // Another one each time.
    Acme::waiting = [] { Acme::description.resize(Acme::description.size() + 8); };
    CHECK(value(db, Balance) == "P0001 bank.balance: the service says something else of itself each time that it is asked (h2://bank.example:443) {\"kind\": \"unavailable\", \"data\": null}");
}

// What a run did, step by step: a call too, and a stub in its place.
TEST_CASE("sql reeve services: calls in reeve_steps", "[sql][reeve][services]")
{
    Reset r;
    auto db = open_db();
    exec(db, Servers);
    const std::string Steps = "select line, kind, name, value from reeve_steps where kind = 'service' and run = (select max(run) from reeve_runs) order by step";
    exec(db, R"(do $$ use service bank;
bank.balance(@{account: "ab"});
try { bank.pay(@{account: "a", cents: 1200}); } catch e { let x = 1; }
bank.close(); $$ language reeve)");
    CHECK(rows(db, Steps) == R"(2|service|bank.balance|{"given": {"account": "ab"}, "got": 20000000000}
3|service|bank.pay|{"given": {"account": "a", "cents": 1200}, "error": "bank.pay: only 10.00 there"}
4|service|bank.close|{"given": null, "got": null})");
    exec(db, R"(select reeve_try('use service bank;
stub bank { fn balance(p) { let y = 2; return 7; } }
bank.balance(@{account: "ab"});'))");
    CHECK(rows(db, Steps) == R"(3|service|bank.balance|{"given": {"account": "ab"}, "got": 7})");
}

// A description comes from outside too: any byte of it changed, it is read or refused.
TEST_CASE("sql reeve services: descriptions that are none", "[sql][reeve][services]")
{
    const Bytes good = file("acme.desc");
    REQUIRE(service::read_description(good));
    std::mt19937_64 rng(11);
    size_t read = 0, refused = 0;
    for (size_t k = 0; k < 20000; k++) {
        Bytes b = good;
        for (size_t n = 1 + rng() % 3; n > 0; n--) b[rng() % b.size()] = uint8_t(rng());
        const auto d = service::read_description(b);
        d ? read++ : refused++;
        if (!d) CHECK(to_string(d.error()).contains("the description of the service cannot be read"));
    }
    CHECK(read > 0);
    CHECK(refused > 1000);
    for (size_t n = 0; n < good.size(); n += 8) CHECK(!service::read_description(std::span(good).first(n)));
}

// What an action's caller may think of a call that did not come to its end (a `once`).
TEST_CASE("sql reeve services: a call of an action", "[sql][reeve][services]")
{
    Reset r;
    const auto dir = std::filesystem::temp_directory_path() / std::format("reeve-services-actors-{}", ::getpid());
    std::filesystem::remove_all(dir);
    {
        std::shared_ptr<ActorHost> host;
        auto db = open_db();
        Database::ServerHooks hooks;
        hooks.actors = [&](bool make) -> Expected<std::shared_ptr<ActorHost>> {
            if (!host && make) {
                ActorHost::Settings s;
                s.shards = 1;
                s.pin = false;
                LOGOS_TRY(host, ActorHost::open(dir.string(), s));
                auto session = db.session();
                LOGOS_TRY_VOID(host->resume(session));
            }
            return host;
        };
        db.set_server_hooks(std::move(hooks));
        exec(db, Servers);
        const std::string Till = R"(
pub actor till {
    pub event ask(n: int, account: text, cents: bigint);
    pub event ask_twice(n: int);
    pub state said(n: int, what: text);
    event done(n: int, what: text);
    on ask(n, account, cents) { do pay(n, account, cents); }
    on ask_twice(n) { do twice(n); }
    on done(n, what) { sql insert into said values ($n, $what); }
    on pay.failed(n, account, cents, why) { sql insert into said values ($n, 'failed: ' || $why); }
    on pay.unknown(n, account, cents) { sql insert into said values ($n, 'unknown'); }
    on twice.failed(n, why) { sql insert into said values ($n, 'failed: ' || $why); }
    on twice.unknown(n) { sql insert into said values ($n, 'unknown'); }
    do pay(n: int, account: text, cents: bigint) once {
        let r = bank.pay(@{account: $account, cents: $cents});
        send self.done(n, r.Paid.receipt);
    }
    do twice(n: int) once { bank.close(); bank.balance(@{account: "none"}); }
}
)";
        module(db, "module m; use service bank;" + Till);
        const auto a = rows(db, "select m.till_new()");
        const auto settle = [&] {
            for (;;) {
                host->rest();
                if (!host->waiting()) return;
                auto x = host->next();
                REQUIRE(x);
                auto session = db.session();
                with_peers(session);
                host->run(session, x);
            }
        };
        const auto ask = [&](int n, std::string_view account, int cents) {
            exec(db, std::format("select m.till_ask('{}', {}, '{}', {})", a, n, account, cents));
            settle();
            return rows(db, std::format("select what from m.till_said where n = {}", n));
        };
        CHECK(ask(1, "ann", 5) == "r-ann");
        CHECK(ask(2, "ann", 5000) == "failed: bank.pay: only 10.00 there");      // the service has refused
        Acme::instead = [](std::span<const uint8_t>) -> Expected<Bytes> { return service_unavailable("nobody is there"); };
        CHECK(ask(3, "ann", 5) == "failed: nobody is there");                    // it was not reached
        Acme::instead = [](std::span<const uint8_t>) -> Expected<Bytes> { return service_no_answer("the line broke"); };
        CHECK(ask(4, "ann", 5) == "unknown");
        Acme::instead = [](std::span<const uint8_t>) -> Expected<Bytes> { return Bytes(16, 0xEE); };
        CHECK(ask(5, "ann", 5) == "unknown");                                    // it has answered something
        Acme::instead = {};
        exec(db, std::format("select m.till_ask_twice('{}', 6)", a));            // the first call has done something
        settle();
        CHECK(rows(db, "select what from m.till_said where n = 6") == "unknown");

        // V1 for the same: with stubs in a test.
        module(db, "module t; use service bank;" + Till + R"(
test "outcomes" {
    stub bank {
        fn pay(p) {
            if p.account == "away" { fail("unavailable", "nobody is there"); }
            if p.account == "lost" { fail("no_answer", "the line broke"); }
            if p.cents > 1000 { fail("NoMoney", "", @{message: "only 10.00 there", short_of: ${p.cents - 1000}}); }
            return @{Paid: @{receipt: "r-${p.account}", cents: ${p.cents}}};
        }
        fn close() { }
        fn balance(p) { fail("service_error", "", "no such account"); }
    }
    let a = till.new();
    send a.ask(1, "ann", 5);
    send a.ask(2, "ann", 5000);
    send a.ask(3, "away", 5);
    send a.ask(4, "lost", 5);
    send a.ask_twice(6);
    pass("0 seconds");
    let said = rows(sql select n, what from t.till_said order by n);
    assert(said == @[@{n: 1, what: "r-ann"}, @{n: 2, what: "failed: bank.pay: only 10.00 there"}, @{n: 3, what: "failed: nobody is there"}, @{n: 4, what: "unknown"}, @{n: 6, what: "unknown"}], said);
}
)");
        CHECK(rows(db, "select ok, error->>'message' from t.test()") == "t|NULL");
        CHECK(host->stop());
    }
    std::filesystem::remove_all(dir);
}
