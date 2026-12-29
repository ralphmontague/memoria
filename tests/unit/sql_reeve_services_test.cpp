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

#include <pthread.h>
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
    // The session that its objects are of. Another one begins when a test says so.
    struct Held: ServiceHold {
        acme::service::Objects objects;
        bool over{};
        explicit Held(uint64_t n): objects(n) {}
        static acme::service::Objects::Id id(const ServiceObjectId& of)
        {
            acme::service::Objects::Id r;
            static_assert(sizeof(r) == sizeof(of));
            std::memcpy(&r, of.data(), of.size());
            return r;
        }
        void release(const ServiceObjectId& of) noexcept override { if (!over) objects.release(id(of)); }
        void lost() noexcept override { losses++; }
    };
    static inline std::shared_ptr<Held> session;
    static inline int losses = 0;
    // What a call to the store, or to an object, gives; and what it sends.
    std::optional<Bytes> held(const ServiceTo& whom, std::span<const uint8_t> command, std::vector<Bytes>& sent)
    {
        CHECK((!whom.by || whom.by == session));
        CHECK((!whom.object || whom.by == session));
        return session->objects.call(whom.object ? std::optional(Held::id(*whom.object)) : std::nullopt, command, [&](Bytes b) { return sent.push_back(std::move(b)), true; });
    }

    Expected<std::optional<ServiceReply>> call(const ServiceTo& whom, const Digest& digest, std::span<const uint8_t> command, const ServiceCaller& from) override
    {
        LOGOS_TRY(auto r, answer(whom, digest, command, from));
        if (!r) return std::optional<ServiceReply>();
        return std::optional(ServiceReply{std::move(*r), whom.gives ? session : nullptr});
    }
    Expected<std::optional<Bytes>> answer(const ServiceTo& whom, const Digest& digest, std::span<const uint8_t> command, const ServiceCaller& from)
    {
        calls++;
        seen = to;
        caller = from;
        last.assign(command.begin(), command.end());
        CHECK(reinterpret_cast<uintptr_t>(command.data()) % 8 == 0);
        if (waiting) waiting();
        if (strict && digest != Sha256::hash(std::span<const uint8_t>(description.empty() ? file("acme.desc") : description))) return std::optional<Bytes>();
        if (instead) return instead(command);
        if (whom.interface == "acme.Store") {
            if (whom.by && session->over) return service_unavailable("the connection is gone");
            std::vector<Bytes> none;
            auto r = held(whom, command, none);
            CHECK(none.empty());
            if (!r) return service_unavailable("no such object");
            return r;
        }
        auto r = acme::service::answer(command);
        if (!r) return service_failed("no such command");
        return r;
    }


    // A call with streams. It has all that it sends at once, and gives it one after another.
    struct Stream: ServiceStream {
        std::vector<Bytes> messages;
        Bytes answer;
        size_t at{};
        bool over{};
        ~Stream() override
        {
            open_now--;
            if (!over) left++;
        }
        Expected<std::optional<Bytes>> next(const ServiceCaller& from) override
        {
            REQUIRE(!over);
            nexts++;
            caller = from;
            if (waiting) waiting();
            if (at == breaks_at) {
                over = true;
                return breaks();
            }
            if (at < messages.size()) return std::optional(messages[at++]);
            over = true;
            return std::optional<Bytes>();
        }
        bool ready() const override { return at < messages.size() && at % 3 == 1; }
        Bytes reply() override { return std::move(answer); }
        std::shared_ptr<ServiceHold> of;
        std::shared_ptr<ServiceHold> by() const override { return of; }
    };
    static inline int opened = 0, open_now = 0, left = 0, nexts = 0;
    static inline size_t breaks_at = SIZE_MAX;                  // after so many messages
    static inline std::function<Unexpected()> breaks;
    static inline std::function<void(std::vector<Bytes>&, Bytes&)> spoils;
    static inline std::vector<ServiceMessages> given;

    Expected<std::shared_ptr<ServiceStream>> open(const ServiceTo& whom, const Digest& digest, std::span<const uint8_t> command, std::vector<ServiceMessages> inputs,
                                                  size_t outputs, const ServiceCaller& from) override
    {
        calls++;
        opened++;
        caller = from;
        last.assign(command.begin(), command.end());
        if (waiting) waiting();
        if (strict && digest != Sha256::hash(std::span<const uint8_t>(description.empty() ? file("acme.desc") : description))) return std::shared_ptr<ServiceStream>();
        auto s = std::make_shared<Stream>();
        open_now++;
        if (whom.interface == "acme.Store") {
            auto r = held(whom, command, s->messages);
            REQUIRE(r);
            s->answer = std::move(*r);
            if (whom.gives) s->of = session;
            if (spoils) spoils(s->messages, s->answer);
            return s;
        }
        std::vector<size_t> taken(inputs.size());
        auto answer = acme::service::talk(command, [&](Bytes b) { return s->messages.push_back(std::move(b)), true; },
            [&](size_t k) -> std::expected<std::optional<Bytes>, int> {
                if (taken[k] == inputs[k].size()) return std::optional<Bytes>();
                const auto m = inputs[k][taken[k]++];
                CHECK(reinterpret_cast<uintptr_t>(m.data()) % 8 == 0);
                return std::optional(Bytes(m.begin(), m.end()));
            });
        REQUIRE(answer);
        CHECK((outputs == 1 || s->messages.empty()));
        s->answer = std::move(*answer);
        if (spoils) spoils(s->messages, s->answer);
        given = std::move(inputs);
        return s;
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
        Acme::opened = Acme::open_now = Acme::left = Acme::nexts = 0;
        Acme::breaks_at = SIZE_MAX;
        Acme::breaks = [] { return service_no_answer("the line broke"); };
        Acme::spoils = {};
        Acme::given.clear();
        Acme::session = std::make_shared<Acme::Held>(1);
        Acme::losses = 0;
    }
    ~Reset()
    {
        Acme::spoils = {};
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
                            "create server kinds foreign data wrapper hrpc options (interface 'acme.Kinds', address 'h2://bank.example:443');"
                            "create server talk foreign data wrapper hrpc options (interface 'acme.Talk', address 'h2://bank.example:443');"
                            "create server store foreign data wrapper hrpc options (interface 'acme.Store', address 'h2://bank.example:443');";

void module(Database& db, const std::string& text) { exec(db, "create or replace module as $reeve$" + text + "$reeve$"); }

// The value of an expression, by a piece that keeps it.
std::string value(Database& db, const std::string& expr)
{
    exec(db, "create table if not exists kept(v jsonb); delete from kept");
    const auto said = wrong(db, "do $reeve$ use service bank; use service kinds; use service talk; use service store; let w = " + expr + "; let v = @{v: $w}; sql insert into kept values ($v); $reeve$ language reeve");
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

// As deep as Writ goes, there and back; and deeper.
TEST_CASE("sql reeve services: a deep document", "[sql][reeve][services]")
{
    const Reset reset;
    auto db = open_db();
    exec(db, Servers);
    const auto nested = [](int n) { return std::format("do $reeve$ use service kinds; let a = @[1]; for i in 0..{} {{ a = @[$a]; }} assert(kinds.echo(@{{any: $a}}) == a, \"another\"); $reeve$ language reeve", n); };
    exec(db, nested(4000));
    CHECK(wrong(db, nested(4100)).starts_with("54001 "));
    CHECK(wrong(db, nested(100000)).starts_with("54001 "));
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
    CHECK(Acme::seen.user.empty());
    exec(db, "alter user mapping for current_user server bank options (add user 'robot')");
    (void)value(db, "bank.close()");
    CHECK(Acme::seen.user == "robot");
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
    // One that stands in fewer, and would take 100 times the message's bytes.
    const auto many = [&](int inner) {
        return [&, inner](lw::WritCtr& d) {
            auto m = must(d.make_object_map(1));
            REQUIRE(m.put("a", must(lw::make_i64_in(d.arena(), 1))));
            auto part = must(d.make_array(uint64_t(inner)));
            for (int i = 0; i < inner; i++) REQUIRE(part.push_back(m.to_anyval()));
            auto all = must(d.make_array(10'000));
            for (int i = 0; i < 10'000; i++) REQUIRE(all.push_back(part.to_anyval()));
            return all.to_anyval();
        };
    };
    CHECK(with("len(kinds.echo(@{any: 1}))", many(1)).contains("one part of it stands in too many places"));
    CHECK(with("len(kinds.echo(@{any: 1}))", [&](lw::WritCtr& d) {          // honest: each its own
        auto all = must(d.make_array(10'000));
        for (int i = 0; i < 10'000; i++) {
            auto m = must(d.make_object_map(1));
            REQUIRE(m.put("a", must(lw::make_i64_in(d.arena(), i))));
            REQUIRE(all.push_back(m.to_anyval()));
        }
        return all.to_anyval();
    }) == "10000");
    // A name that is there twice: a map of Writ made so by hand, its second name written over.
    Acme::instead = [&](std::span<const uint8_t>) -> Expected<Bytes> {
        auto doc = document();
        auto m = must(doc.make_object_map(2));
        REQUIRE((m.put("name_a", must(lw::make_i64_in(doc.arena(), 1))) && m.put("name_b", must(lw::make_i64_in(doc.arena(), 2)))));
        auto b = image(doc, m.to_anyval());
        const auto at = std::ranges::search(b, std::string_view("name_b"), [](uint8_t x, char c) { return x == uint8_t(c); });
        REQUIRE(!at.empty());
        at.back() = 'a';
        return b;
    };
    CHECK(value(db, "kinds.echo(@{any: 1})") == "P0001 kinds.echo: the answer is not what the interface says: name_a: the name is there twice" + Bad);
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
            CHECK(rows(*db, "select srvname, srvoptions from pg_foreign_server order by 1") == "bank|{interface=acme.Bank,address=h2://bank.example:443}\nkinds|{interface=acme.Kinds,address=h2://bank.example:443}\nstore|{interface=acme.Store,address=h2://bank.example:443}\ntalk|{interface=acme.Talk,address=h2://bank.example:443}");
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

// 128 KiB, of which a walk as deep as the data would need more.
void on_a_small_stack(std::function<void()> f)
{
    pthread_attr_t at;
    REQUIRE(pthread_attr_init(&at) == 0);
    REQUIRE(pthread_attr_setstacksize(&at, 128 << 10) == 0);
    pthread_t t;
    REQUIRE(pthread_create(&t, &at, [](void* x) -> void* { (*static_cast<std::function<void()>*>(x))(); return nullptr; }, &f) == 0);
    REQUIRE(pthread_join(t, nullptr) == 0);
    pthread_attr_destroy(&at);
}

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
    {
        // Thousands of schemas, each in the one before it, and an object in the last: found on a small stack.
        service::Description d;
        const int n = 3000;
        for (int i = 0; i < n; i++) {
            service::Schema s{std::format("a.S{}", i), uint64_t(i + 1), {}};
            service::Field f{"a", 0, {}, {}, {}};
            if (i + 1 < n) f.type = {.kind = service::Type::schema, .of = i + 1};
            else f.type = {.kind = service::Type::ref, .name = "a.Last"};
            s.fields.push_back(std::move(f));
            d.schemas.push_back(std::move(s));
        }
        service::Method get;
        get.name = "get";
        get.command.code = 1;
        get.result = {.kind = service::Type::schema, .of = 0};
        d.interfaces.push_back({"a.I", {get}});
        get.result = {.kind = service::Type::integer, .bits = 64, .sign = true};
        d.interfaces.push_back({"a.Last", {get}});
        const auto bytes = service::write_description(d);
        REQUIRE(bytes);
        service::DescriptionP read;
        on_a_small_stack([&] { if (auto r = service::read_description(*bytes)) read = *r; });
        REQUIRE(read);
        CHECK(read->interfaces[0].methods[0].gives);
        CHECK(!read->interfaces[1].methods[0].gives);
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

// ---- SV4: streams

namespace {

// The steps of a program, each what it says or its error.
const std::string Told = R"(
        fn told(e) { return "${e.kind}: ${e.message}"; }
)";
std::string run(Database& db, const std::string& body)
{
    exec(db, "create table if not exists kept(v jsonb); delete from kept");
    module(db, "module s; use service bank; use service talk;" + Told + "pub task go() { let said = @[]; " + body + " let v = @{v: $said}; sql insert into kept values ($v); }");
    const auto r = wrong(db, "call s.go()");
    CHECK(Acme::open_now == 0);           // a run holds no stream of its own after its end
    return r == "no error" ? rows(db, "select v->'v' from kept") : r;
}

}

TEST_CASE("sql reeve services: a stream is read", "[sql][reeve][services]")
{
    Reset r;
    auto db = open_db();
    exec(db, Servers);
    CHECK(run(db, R"(for p in talk.tell(@{how: "x", n: 3}) { said.push(p); })") == R"([{"n": 0, "text": "x"}, {"n": 1, "text": "x"}, {"n": 2, "text": "x"}])");
    CHECK(run(db, R"(let s = talk.tell(@{how: "x", n: 3}); for i, p in s { said.push(i * 10 + p.n); } said.push(s.result());)") == R"([0, 11, 22, {"cents": 6, "parts": 3}])");
    CHECK(run(db, R"(let s = talk.tell(@{how: "x", n: 0}); said.push(rows(s)); said.push(s.result());)") == R"([[], {"cents": 0, "parts": 0}])");
    CHECK(run(db, R"(let s = talk.tell(@{how: "x", n: 2}); said.push(@[$p.n for p in s if p.n > 0]); said.push(s.result().parts); said.push(s.result().cents);)") == "[[1], 2, 4]");
    CHECK(run(db, R"(said.push(len(rows(talk.tell(@{how: "x", n: 5000})))); said.push("${talk.tell(@{how: "x", n: 1})}");)") == R"([5000, "<a stream>"])");
    CHECK(Acme::left == 1);
    // Both ways, with nulls; and a stream in alone is a call as any other.
    CHECK(run(db, R"(for x in talk.each(@{by: 3, xs: @[1, 0, 2]}) { said.push(x); })") == "[3, null, 6]");
    CHECK(run(db, R"(said.push(talk.add(@{how: "", items: @[@{sku: "a", qty: 2}, @{sku: "b", qty: 3, parts: 10}]}));)") == "[32]");
    CHECK(run(db, R"(said.push(talk.add(@{how: "", items: ${sql select 's' || g as sku, g as qty from generate_series(1, 1000) g}}));)") == "[500500]");
    CHECK(Acme::given[0].size() == 1000);
    CHECK(run(db, R"(said.push(talk.mix(@{b: @["x"], a: @["ü", "", "z"]})); said.push(talk.mix(@{a: @[], b: @[]}));)") == R"(["ü,,z|x", "|"])");
    // Of one program two at a time, and calls of others in between.
    CHECK(run(db, R"(let a = talk.tell(@{how: "a", n: 2}); for x in a { for y in talk.tell(@{how: "b", n: 2}) { said.push("${x.text}${x.n}${y.text}${y.n} ${bank.balance(@{account: "q"})}"); } })")
          == R"(["a0b0 10000000000", "a0b1 10000000000", "a1b0 10000000000", "a1b1 10000000000"])");
    // Its rows go where an array goes.
    CHECK(run(db, R"(let q = rows(talk.tell(@{how: "x", n: 4})); said.push(value(sql select sum(n)::int from $q));)") == "[6]");
    CHECK(run(db, R"(said.push(talk.add(@{how: "", items: @[@{sku: $p.text, qty: ${p.n}} for p in talk.tell(@{how: "x", n: 4})]}));)") == "[6]");
}

TEST_CASE("sql reeve services: a stream's end", "[sql][reeve][services]")
{
    Reset r;
    auto db = open_db();
    exec(db, Servers);
    // What the service says after the last message is the loop's error, after all the messages; and result()'s.
    const std::string Loop = R"(let s = talk.tell(@{how: "poor", n: 2}); try { for p in s { said.push(p.n); } said.push("whole"); } catch e { said.push(told(e)); } try { said.push(s.result()); } catch e { said.push(e.data); })";
    CHECK(run(db, Loop) == R"([0, 1, "NoMoney: talk.tell: no more money", {"message": "no more money", "short_of": 2}])");
    CHECK(wrong(db, "do $$ use service talk; for p in talk.tell(@{how: \"poor\", n: 1}) { } $$ language reeve") == R"(P0001 talk.tell: no more money {"kind": "NoMoney", "data": {"message": "no more money", "short_of": 1}})");
    CHECK(run(db, R"(try { said.push(rows(talk.tell(@{how: "poor", n: 2}))); } catch e { said.push(told(e)); })") == R"(["NoMoney: talk.tell: no more money"])");
    Acme::breaks_at = 1;
    CHECK(run(db, Loop) == R"([0, "no_answer: the line broke", null])");
    Acme::breaks = [] { return Unexpected(make_error(ErrorCode::CLOSED, "gone")); };
    CHECK(run(db, Loop).starts_with(R"([0, "no_answer: talk.tell: )"));
    Acme::breaks_at = SIZE_MAX;
    CHECK(Acme::left == 0);
    // A message that is none ends it, and the call with it.
    Acme::spoils = [](std::vector<Bytes>& all, Bytes&) {
        auto doc = document();
        all[1] = image(doc, must(lw::make_str_in(doc.arena(), "x")));
    };
    CHECK(run(db, Loop) == R"([0, "bad_answer: talk.tell: the answer is not what the interface says: parts[1]: a text, acme.Part expected", null])");
    CHECK(Acme::left == 1);
    Acme::spoils = [](std::vector<Bytes>& all, Bytes&) { all[0].assign(24, 0xEE); };
    CHECK(run(db, Loop).starts_with(R"(["bad_answer: )"));
    Acme::spoils = [](std::vector<Bytes>&, Bytes& answer) { answer = acme::service::part(1, "x"); };
    CHECK(run(db, Loop).starts_with(R"([0, 1, "bad_answer: talk.tell: the answer is not what the interface says: )"));
    Acme::spoils = {};
    // Left early, each way, and never begun; the service is told each time.
    Acme::left = 0;
    CHECK(run(db, R"(let s = talk.tell(@{how: "x", n: 9}); for p in s { if p.n == 2 { break; } said.push(p.n); } try { s.result(); } catch e { said.push(told(e)); } try { for p in s { } } catch e { said.push(told(e)); })")
          == R"([0, 1, "55000: the stream of `talk.tell` was left before its end, and the call was given up: it has no result", "55000: the stream of `talk.tell` was left before its end: it is read once"])");
    CHECK(Acme::left == 1);
    CHECK(run(db, R"(try { for p in talk.tell(@{how: "x", n: 9}) { fail("mine", "enough"); } } catch e { said.push(told(e)); })") == R"(["mine: enough"])");
    CHECK(Acme::left == 2);
    module(db, "module u; use service talk; pub task first(n: int) -> int { for p in talk.tell(@{how: \"x\", n: $n}) { return p.n; } return -1; } pub task whole() { let s = talk.tell(@{how: \"x\", n: 2}); return; }");
    CHECK(run(db, "") == "[]");
    exec(db, "call u.first(5); call u.whole()");
    CHECK(Acme::left == 4);
    CHECK(Acme::open_now == 0);
    CHECK(run(db, R"(let s = talk.tell(@{how: "x", n: 2}); try { s.result(); } catch e { said.push(told(e)); } for p in s { try { s.result(); } catch e { said.push(p.n); } try { rows(s); } catch e { said.push(told(e)); } } try { rows(s); } catch e { said.push(told(e)); } said.push(s.result().parts);)")
          == R"(["55000: the stream of `talk.tell` has not been read to its end", 0, "55000: the stream of `talk.tell` is being read already: it is read once", 1, "55000: the stream of `talk.tell` is being read already: it is read once", "55000: the stream of `talk.tell` has been read: it is read once", 2])");
    // One that a function without a name holds, itself held by it: it ends with the run.
    Acme::left = 0;
    CHECK(run(db, R"(let f = null; let s = talk.tell(@{how: "x", n: 2}); f = fn() { let g = f; return rows(s); }; said.push(1);)") == "[1]");
    CHECK(Acme::left == 1);
}

TEST_CASE("sql reeve services: where a stream cannot be", "[sql][reeve][services]")
{
    Reset r;
    auto db = open_db();
    exec(db, Servers);
    exec(db, "create table t(x jsonb)");
    const auto says = [&](const std::string& body) { return run(db, "let s = talk.tell(@{how: \"x\", n: 2}); try { " + body + " } catch e { said.push(told(e)); }"); };
    CHECK(says("sql insert into t values ($s);") == R"(["42804: a stream is no value of SQL"])");
    CHECK(says("let d = @{a: $s}; sql insert into t values ($d);") == R"(["0A000: a stream cannot be stored or sent"])");
    CHECK(says("let q = rows(sql select * from $s);").contains("a stream"));
    CHECK(says("said.push(len(s));") == R"(["42804: `len` takes an array, a text or a document, and here is a stream"])");
    CHECK(says("said.push(s.text);").contains("a stream"));
    CHECK(says("s.rest();") == R"(["42883: a stream has no function `rest`"])");
    CHECK(says("talk.add(@{how: \"\", items: $s});") == R"(["42804: talk.add: items: a stream, a stream of acme.Item expected"])");
    CHECK(says("bank.balance(@{account: $s});") == R"(["42804: bank.balance: account: a stream, text expected"])");
    CHECK(Acme::left == 8);
    // The arguments: nothing goes when something does not fit.
    Acme::calls = 0;
    const auto call = [&](const std::string& c) { return value(db, c); };
    CHECK(call("talk.add(@{how: \"\", items: ${@[@{sku: \"a\", qty: 1}, @{sku: \"b\"}]}})") == "42703 talk.add: items[1].qty: missing, i32 expected");
    CHECK(call("talk.add(@{how: \"\", items: 5})") == "42804 talk.add: items: an int, a stream of acme.Item expected (it is an array or a query)");
    CHECK(call("talk.add(@{how: \"\", item: @[]})").starts_with("42703 talk.add: "));
    CHECK(call("talk.add(@{how: \"\"})") == "42703 talk.add: items: missing, a stream of acme.Item expected (an empty array, `@[]`, is an empty stream)");
    CHECK(call("talk.each(@{by: 1, xs: @[1, \"2\"]})") == "42804 talk.each: xs[1]: a text (\"2\"), i64 expected");
    // A query of one column gives its values where plain ones are wanted, and one of two does not.
    CHECK(call("rows(talk.each(@{by: 2, xs: ${sql select g from generate_series(1, 3) g}}))") == "[2, 4, 6]");
    CHECK(call("rows(talk.each(@{by: 2, xs: ${rows(sql select 5)}}))") == "[10]");
    CHECK(call("rows(talk.each(@{by: 2, xs: ${sql select 1, 2}}))") == "42804 talk.each: xs[0]: a document, i64 expected");
    CHECK(call("rows(talk.each(@{by: 2, xs: ${sql select null::int}}))") == "42804 talk.each: xs[0]: null, i64 expected");
    CHECK(call("rows(talk.each(@{by: 2, xs: @[@{g: 1}]}))") == "42804 talk.each: xs[0]: a document, i64 expected");
    Acme::calls = 0;
    CHECK(call("talk.two()") == "0A000 `talk.two` sends 2 streams at once, and a program reads one (an interface whose method sends one, of an enum, says the same)");
    CHECK(Acme::calls == 0);
    // In a transaction of the program's: neither called nor read there, by whatever way.
    const std::string Not = "25001: ";
    CHECK(says("transaction { for p in s { } }").starts_with("[\"25001: the stream of `talk.tell` cannot be read here"));
    CHECK(says("let f = fn() { return rows(s); }; transaction { f(); }").starts_with("[\"25001: "));
    CHECK(run(db, "let f = fn() { return bank.close(); }; try { transaction { sql insert into t values ('1'); f(); } } catch e { said.push(told(e)); } said.push(value(sql select count(*) from t));")
          == R"(["25001: `bank.close` cannot be called here: a transaction goes on, and it would end", 0])");
    CHECK(run(db, "said.push(error_of(fn() { bank.close(); }).message);").contains("a transaction goes on"));
    exec(db, "create or replace module as $$module h; pub fn twice(f) { f(); f(); } $$");
    CHECK(run(db, "").starts_with("[]"));
    CHECK(wrong(db, "do $$ use h; use service bank; h.twice(fn() { bank.close(); }); $$ language reeve").starts_with("25001 `bank.close` cannot be called here: a transaction goes on, and it would end (a function runs in the transaction of its caller"));
    module(db, "module k; pub task small() { sql insert into t values ('2'); } pub task large() { let f = fn() { small(); }; transaction { sql insert into t values ('1'); f(); } }");
    CHECK(wrong(db, "call k.large()").starts_with("25001 the task `small` cannot be called here"));
    CHECK(rows(db, "select count(*) from t") == "0");
    // The text says it where it can be seen.
    const auto made = [&](const std::string& body) { return wrong(db, "create or replace module as $reeve$module x; use service talk; pub task go() { " + body + " }$reeve$"); };
    exec(db, "select reeve_service('talk', true)");
    CHECK(made("talk.tell(@{how: \"x\", n: 1});").contains("`talk.tell` gives a stream, and nobody reads it here"));
    CHECK(made("talk.add(@{how: \"x\"});").contains("talk.add: items: missing, a stream of acme.Item expected"));
    CHECK(made("talk.add(@{how: \"x\", items: 5});").contains("talk.add: items: a number, a stream of acme.Item expected"));
    CHECK(made("talk.add(@{how: \"x\", items: @[@{sku: 5, qty: 1}]});").contains("talk.add: items[0].sku: a number, text expected"));
    CHECK(made("talk.add(@{how: \"x\", items: @[], itemz: @[]});").contains("itemz: there is no such field"));
    CHECK(made("let x = talk.two();").contains("`talk.two` sends 2 streams at once"));
    CHECK(made("let x = stream(@[]);").contains("`stream` makes what a stub gives, in a test"));
    CHECK(made("for p in talk.tell(@{how: \"x\", n: 1}) { } let y = talk.add(@{how: \"x\", items: ${sql select 1}}); talk.add(@{how: \"x\", items: @[]});") == "no error");
}

// Nothing of the database is held while the program waits, and what it did before is there for others.
TEST_CASE("sql reeve services: a stream and transactions", "[sql][reeve][services]")
{
    Reset r;
    auto db = open_db();
    exec(db, Servers);
    exec(db, "create table t(n int); create table seen(n int)");
    auto other = db.session();
    int waits = 0;
    std::string sums;
    Acme::waiting = [&] {
        if (!Acme::opened) return;
        exec(other, "insert into seen values (1)");
        sums += rows(other, "select count(*) from t") + " ";
        waits++;
    };
    CHECK(run(db, R"(sql insert into t values (0); for p in talk.tell(@{how: "x", n: 3}) { sql insert into t values (${p.n}); said.push(value(sql select count(*) from seen)); })") == "[2, 3, 4]");
    CHECK(sums == "1 1 2 3 4 ");
    CHECK(waits == 5);
    // The deadline and the interrupt are those of the statement.
    exec(db, "set statement_timeout = '70s'");
    CHECK(run(db, R"(said.push(len(rows(talk.tell(@{how: "x", n: 1}))));)") == "[1]");
    CHECK(Acme::caller.until < std::chrono::steady_clock::now() + std::chrono::seconds(71));
    CHECK(Acme::caller.interrupt);
    Acme::waiting = [&] { if (Acme::nexts == 1) db.interrupt()->request(); };
    Acme::nexts = 0;
    Acme::breaks_at = 0;
    Acme::left = 0;
    CHECK(run(db, R"(try { for p in talk.tell(@{how: "x", n: 5}) { } } catch e { })").starts_with("57014 "));
}

TEST_CASE("sql reeve services: a service with streams that has become another one", "[sql][reeve][services]")
{
    Reset r;
    auto db = open_db();
    exec(db, Servers);
    Acme::strict = true;
    CHECK(run(db, R"(said.push(len(rows(talk.tell(@{how: "x", n: 2}))));)") == "[2]");
    CHECK(Acme::described == 1);
    Acme::description = file("acme.desc");
    Acme::description.resize(Acme::description.size() + 8);
    CHECK(run(db, R"(said.push(len(rows(talk.tell(@{how: "x", n: 2})))); said.push(talk.add(@{how: "", items: @[@{sku: "a", qty: 2}]}));)") == "[2, 2]");
    CHECK(Acme::described == 2);
}

// A run empties the variables of functions that hold themselves (ASan says whether it does); what a stub gives to
// the test is the test's, though it was made while an action ran.
TEST_CASE("sql reeve services: a stub's function outlives the action", "[sql][reeve][services]")
{
    Reset r;
    auto db = open_db();
    exec(db, Servers);
    module(db, R"(module m; use service bank;
        pub actor a { pub event go(); on go() { do shut(); } do shut() once { bank.close(); } }
        test "kept" {
            let kept = null; let calls = 0;
            stub bank { fn close() { let n = 5; let again = null; again = fn(k) { if k == 0 { return n; } n = n + 1; return again(k - 1); }; kept = again; calls = calls + 1; return null; } }
            let x = a.new();
            send x.go();
            pass(interval("1 second"));
            assert(calls == 1);
            assert(kept(2) == 7, "${kept(0)}");
            assert(kept(0) == 7);
        })");
    CHECK(rows(db, "select ok, error->>'message' from m.test()") == "t|NULL");
}

// V1, with streams: the same with a stub.
TEST_CASE("sql reeve services: a stub's stream is as the service's", "[sql][reeve][services]")
{
    Reset r;
    auto db = open_db();
    exec(db, Servers);
    exec(db, "create table got(n serial, v jsonb)");
    const std::string Calls = R"(
        fn told(e) { return @{kind: ${e.kind}, message: ${e.message}, data: ${e.data}}; }
        pub task all() -> any {
            let r = @[];
            for how in @["x", "poor", "lost"] {
                let s = talk.tell(@{how: $how, n: 3});
                try { for i, p in s { r.push(@[$i, $p]); } r.push(s.result()); } catch e { r.push(told(e)); }
                try { r.push(s.result()); } catch e { r.push(told(e)); }
            }
            r.push(rows(talk.each(@{by: 2, xs: ${sql select g from generate_series(1, 0) g}})));
            r.push(rows(talk.each(@{by: 2, xs: ${sql select g from generate_series(1, 3) g}})));
            r.push(rows(talk.each(@{by: 2, xs: @[1, 0, 5]})));
            for how in @["", "none"] {
                try { r.push(talk.add(@{how: $how, items: @[@{sku: 1.5, qty: 2}, @{sku: "b", qty: 3, parts: 10}]})); } catch e { r.push(told(e)); }
            }
            r.push(talk.mix(@{a: @["a"], b: @["b", "c"]}));
            for a in @[@{how: "x"}, @{how: "x", n: 1, z: 1}] { try { r.push(rows(talk.tell(a))); } catch e { r.push(told(e)); } }
            let bad = @[@{sku: "a"}];
            try { talk.add(@{how: "", items: $bad}); } catch e { r.push(told(e)); }
            for p in talk.tell(@{how: "x", n: 3}) { if p.n == 1 { break; } r.push(p.n); }
            let f = fn() { return rows(talk.tell(@{how: "x", n: 1})); };
            try { transaction { f(); } } catch e { r.push(told(e)); }
            return r;
        }
)";
    const std::string Stubs = R"(
        stub talk {
            fn tell(p) {
                let parts = @[@{n: $i, text: $p.how} for i in 0..p.n];
                if p.how == "poor" { return stream(parts, fn() { fail("NoMoney", "is not told", @{message: "no more money", short_of: $p.n}); }); }
                if p.how == "lost" { return stream(parts, fn() { fail("no_answer", "the line broke"); }); }
                return stream(parts, @{parts: $p.n, cents: ${p.n * 2}});
            }
            fn each(p) { return stream(@[${if_null(x * p.by)} for x in p.xs]); }
            fn add(p) { if p.how == "none" { fail("service_error", "is not told", "nothing is added"); } return sum(@[${i.qty * i.parts} for i in p.items]); }
            fn mix(p) { return "a|b,c"; }
        }
)";
    // What a loop that is cut has got is the same: the service breaks where the stub does.
    Acme::breaks_at = SIZE_MAX;
    Acme::spoils = {};
    const std::string Zero = "fn if_null(x) { if x == 0 { return null; } return x; }\n";
    const std::string keep = "pub task keep() { let v = all(); sql insert into got(v) values ($v); }\n";
    const std::string test = "test \"as the service\" { " + Stubs + " let v = all(); let w = value(sql select v from got order by n limit 1); assert(v == w, \"${v}\"); }";
    // The service of the test has no "lost": it breaks off there.
    int tells = 0;
    Acme::waiting = [&] {
        if (Acme::last.empty()) return;          // it is asked for the description
        auto cmd = must(logos::idl::document_of(std::span<const uint8_t>(Acme::last)));
        const auto c = acme::Talk__tell::view(cmd.root_object());
        Acme::breaks_at = c && c->how() == "lost" ? 3 : SIZE_MAX;
        tells++;
    };
    exec(db, "select reeve_service('talk', true)");
    module(db, "module m; use service talk;" + Zero + Calls + keep + test);
    exec(db, "call m.keep()");
    CHECK(tells > 10);
    CHECK(rows(db, "select v from got").starts_with(
        R"([[0, {"n": 0, "text": "x"}], [1, {"n": 1, "text": "x"}], [2, {"n": 2, "text": "x"}], {"cents": 6, "parts": 3}, {"cents": 6, "parts": 3}, [0, {"n": 0, "text": "poor"}], )"));
    CHECK(rows(db, "select ok, error->>'message' from m.test()") == "t|NULL");
    // What the service cannot do is the test's error; without a description a stub is taken as it is.
    const auto told = [&](const std::string& stub, const std::string& call) {
        module(db, "module m2; use service talk; test \"t\" { stub talk { " + stub + " } " + call + " }");
        return rows(db, "select ok, error->>'message', error->>'hint' from m2.test()");
    };
    const std::string Tell = "let all = rows(talk.tell(@{how: \"x\", n: 1}));";
    CHECK(told("fn tell(p) { return @[1]; }", Tell) == "f|`talk.tell` gives a stream, and its stub gives an array|`return stream(@[..], result);` in the stub");
    CHECK(told("fn tell(p) { return stream(@[@{n: 1}], @{parts: 1, cents: 1}); }", Tell) == "f|talk.tell: parts[0].text: missing, text expected|NULL");
    CHECK(told("fn tell(p) { return stream(@[]); }", Tell).starts_with("f|talk.tell: null, acme.Used expected"));
    CHECK(told("fn tell(p) { return stream(@[], fn() { fail(\"Shut\", \"\"); }); }", Tell).starts_with("f|talk.tell: `acme.Refusal` has no variant `Shut`"));
    CHECK(told("fn tell(p) { return stream(5); }", Tell).starts_with("f|`stream` takes an array of its messages, and here is an int"));
    CHECK(told("fn add(p) { return stream(@[]); }", "talk.add(@{how: \"\", items: @[]});").starts_with("f|talk.add: a stream, i64 expected"));
    exec(db, "drop server talk");
    CHECK(told("fn tell(p) { return stream(@[1, @{q: $p.how}], 7); }", "let s = talk.tell(@{how: \"x\"}); assert(rows(s) == @[1, @{q: \"x\"}]); assert(s.result() == 7);") == "t|NULL|NULL");
}

TEST_CASE("sql reeve services: streams in reeve_steps", "[sql][reeve][services]")
{
    Reset r;
    auto db = open_db();
    exec(db, Servers);
    const std::string Steps = "select line, name, value, rows from reeve_steps where kind = 'service' and run = (select max(run) from reeve_runs) order by step";
    exec(db, R"(do $$ use service talk;
let s = talk.tell(@{how: "a", n: 2});
for p in s { let x = 1; }
try { let q = rows(talk.tell(@{how: "poor", n: 1})); } catch e { let x = 1; } $$ language reeve)");
    CHECK(rows(db, Steps) == R"(2|talk.tell|{"given": {"how": "a", "n": 2}, "stream": true}|NULL
3|talk.tell|{"messages": 2, "result": {"parts": 2, "cents": 4}}|2
4|talk.tell|{"given": {"how": "poor", "n": 1}, "stream": true}|NULL
4|talk.tell|{"messages": 1, "error": "talk.tell: no more money"}|1)");
}

// ---- Objects (SV6)

namespace {

// What is said instead of `part`; nothing: it is there.
std::string lacks(const std::string& said, std::string_view part) { return said.contains(part) ? std::string() : said; }

}

TEST_CASE("sql reeve services: objects and their methods", "[sql][reeve][services][objects]")
{
    const Reset reset;
    auto db = open_db();
    exec(db, Servers);
    const auto& objects = Acme::session->objects;
    CHECK(value(db, "store.snapshot(@{at: 5}).users().find(@{id: 1})") == "\"u1@5\"");
    CHECK(objects.given == 2);
    CHECK(objects.held() == 0);
    CHECK(value(db, "store.snapshot(@{at: 5}).users().find(@{id: -1})") == "null");
    CHECK(value(db, "rows(store.snapshot(@{at: 3}).users().scan(@{from: 3}))") == R"([{"id": 3, "name": "u3@3"}, {"id": 4, "name": "u4@3"}])");
    // Anywhere in an answer, and none.
    CHECK(value(db, "store.newest(@{there: false})") == "null");
    CHECK(value(db, "store.newest(@{there: true}).at()") == "100");
    CHECK(value(db, "store.pair(@{one: 1, other: 2}).other.at()") == "2");
    CHECK(value(db, "store.pair(@{one: 1, other: -1}).other") == "null");
    // Given back to the service, in a field and in an `Option`.
    CHECK(value(db, "store.at(@{of: ${store.snapshot(@{at: 7})}})") == "7");
    CHECK(value(db, "store.snapshot(@{at: 7}).later(@{than: ${store.snapshot(@{at: 8})}})") == "false");
    CHECK(value(db, "store.snapshot(@{at: 7}).later()") == "true");
    CHECK(objects.held() == 0);
    CHECK(objects.strange == 0);
    // The same one: equal, and counted twice.
    const auto run = [&](const std::string& text) { return wrong(db, "do $reeve$ use service store; use service talk; use service bank; " + text + " $reeve$ language reeve"); };
    CHECK(run("let p = store.pair(@{one: 3, other: 3}); assert(p.one == p.other); assert(store.held() == 2); p = null; assert(store.held() == 0); "
              "let q = store.pair(@{one: 3, other: 4}); assert(q.one != q.other); assert(q.one != 3);") == "no error");
    CHECK(run("let sum = 0; let n = 5; for s in store.each(@{n: 5}) { sum = sum + s.at(); assert(store.held() == n); n = n - 1; } assert(sum == 10);") == "no error");
    CHECK(objects.held() == 0);
    // Variables, functions and closures have it, to the run's end.
    CHECK(run("let s = store.snapshot(@{at: 9}); let all = @[$s, $s]; let f = fn() { return s; }; s = null; assert(store.held() == 1); assert(all[1].at() == 9); assert(f() == null);") == "no error");
    CHECK(run("let s = store.snapshot(@{at: 9}); let d = @{s: $s}; let f = null; f = fn() { return @[$d, $f]; };") == "no error");
    CHECK(lacks(run("let s = store.snapshot(@{at: 9}); fail(\"mine\", \"no\");"), "P0001 no") == "");
    CHECK(run("for s in store.each(@{n: 5}) { break; }") == "no error");          // the rest: the peer's to give back, over HRPC by the session's end
    CHECK(objects.held() == 4);
}

TEST_CASE("sql reeve services: where an object cannot be", "[sql][reeve][services][objects]")
{
    const Reset reset;
    auto db = open_db();
    exec(db, Servers + "create server second foreign data wrapper hrpc options (interface 'acme.Store', address 'h2://bank.example:443')");
    const auto run = [&](const std::string& text) { return wrong(db, "do $reeve$ use service store; use service second; use service bank; let s = store.snapshot(@{at: 5}); " + text + " $reeve$ language reeve"); };
    exec(db, "create table t(v jsonb)");
    constexpr auto Hint = " (it is of this run alone: keep what it takes to ask the service for it again)";
    CHECK(run("sql insert into t values ($s);") == std::string("42804 an object of a service is no value of SQL") + Hint);
    CHECK(run("let d = @{a: $s}; sql insert into t values ($d);") == std::string("0A000 an object of a service cannot be stored or sent") + Hint);
    CHECK(run("bank.pay(@{account: $s, cents: 1});") == "42804 bank.pay: account: an object of a service, text expected");
    CHECK(run("second.at(@{of: $s});") == "0A000 second.at: of: an object of the service `store`, and `second` does not know it");
    CHECK(run("store.at(@{of: ${s.users()}});") == "42804 store.at: of: a `store.Users`, a `store.Snapshot` expected");
    CHECK(lacks(run("store.at(@{of: 5});"), "42804 store.at: of: an int (5), ") == "");
    CHECK(run("s.userz();") == "42883 a `store.Snapshot` has no method `userz` (is `users` meant?)");
    CHECK(lacks(run("s.users(@{a: 1});"), "42703 store.Snapshot.users: a: ") == "");
    CHECK(run("s.users(1, 2);") == "42883 `store.Snapshot.users` takes one document, 2 arguments given (`store.Snapshot.users(@{name: value})`)");
    CHECK(lacks(run("let x = s.at;"), "42809") == "");
    CHECK(run("let f = fn(o) { return o.at(); }; assert(f(s) == 5);") == "no error");
    CHECK(lacks(run("transaction { s.at(); }"), "25001 `store.Snapshot.at` cannot be called here: a transaction goes on") == "");
    CHECK(run("store.snapshot(@{at: -1});") == "P0001 store.snapshot: there is no such time {\"kind\": \"service_error\", \"data\": \"there is no such time\"}");
    CHECK(Acme::session->objects.held() == 0);
    CHECK(Acme::losses == 0);
    // Too many at once; and any number one after another.
    CHECK(lacks(run("let all = @[]; for i in 0..10001 { let x = store.snapshot(@{at: $i}); all.push(x); }"), "54000 this run has 10000 objects of services") == "");
    CHECK(Acme::session->objects.held() == 0);
    CHECK(run("for i in 0..10100 { store.snapshot(@{at: $i}).at(); }") == "no error");
    CHECK(Acme::session->objects.held() == 0);
    // Its session goes: the object is not there, nothing was done, and a new one is of the next session.
    const auto was = Acme::session;
    Acme::waiting = [&] { if (Acme::calls == 1) was->over = true; };
    Acme::calls = -1;
    CHECK(run("let kind = \"\"; try { s.at(); } catch e { kind = e.kind; } assert(kind == \"unavailable\");") == "no error");
    Acme::waiting = {};
    Acme::session = std::make_shared<Acme::Held>(2);
    CHECK(run("assert(s.at() == 5);") == "no error");
    CHECK(Acme::session->objects.held() == 0);
    // An answer that is none: what it gave is of no use, and the session has to end.
    Acme::losses = 0;
    Acme::spoils = [](std::vector<Bytes>& messages, Bytes&) { auto doc = acme::service::document(); messages[1] = acme::service::reply(doc, std::string_view("a text")); };
    CHECK(lacks(run("for x in store.each(@{n: 3}) { x.at(); }"), "P0001 store.each: ") == "");
    CHECK(Acme::losses == 1);
}

TEST_CASE("sql reeve services: objects of a service that becomes another one, and in reeve_steps", "[sql][reeve][services][objects]")
{
    const Reset reset;
    Acme::strict = true;
    auto db = open_db();
    exec(db, Servers);
    CHECK(value(db, "store.held()") == "0");
    Acme::description = file("acme.desc");
    // Between the call that gives an object and that of the object: read again, and made again to the same one.
    const int before = Acme::described, calls = Acme::calls;
    Acme::waiting = [&] { if (Acme::calls == calls + 1) Acme::description.resize(Acme::description.size() + 8); };
    exec(db, "do $$ use service store;\nlet s = store.snapshot(@{at: 5});\nlet u = s.users();\nassert(u.find(@{id: 1}) == \"u1@5\"); $$ language reeve");
    Acme::waiting = {};
    CHECK(Acme::described == before + 1);
    CHECK(Acme::session->objects.given == 2);
    CHECK(Acme::session->objects.held() == 0);
    CHECK(rows(db, "select line, name, value from reeve_steps where kind = 'service' and run = (select max(run) from reeve_runs) order by step") ==
          R"(2|store.snapshot|{"given": {"at": 5}, "got": "<an object of a service>"}
3|store.Snapshot.users|{"given": null, "got": "<an object of a service>"}
4|store.Users.find|{"given": {"id": 1}, "got": "u1@5"})");
    // Of another interface by now: it has no such method, and the object is let go all the same.
    Made m;
    const auto other = m.of("acme.Store", "i64", {});
    Acme::waiting = [&, n = 0]() mutable { if (++n == 1) Acme::description = other; };
    CHECK(lacks(wrong(db, "do $$ use service store; let s = store.snapshot(@{at: 5}); s.users(); $$ language reeve"), "42883 ") == "");
    CHECK(Acme::session->objects.held() == 0);
}

TEST_CASE("sql reeve services: calls of objects checked when the module is made", "[sql][reeve][services][objects]")
{
    const Reset reset;
    auto db = open_db();
    exec(db, Servers);
    CHECK(rows(db, "select reeve_service('store', true) is not null") == "t");
    const auto made = [&](const std::string& call) { return wrong(db, "create or replace module as $reeve$module c; use service store; pub task t(v) { " + call + " }$reeve$"); };
    CHECK(lacks(made("store.snapshot(@{at: 1}).userz();"), "a `store.Snapshot` has no method `userz`") == "");
    CHECK(lacks(made("let x = store.newest(@{there: true}).users().find(@{id: 1, idd: 1});"), "store.Users.find: idd: there is no such field") == "");
    CHECK(lacks(made("store.snapshot(@{at: 1}).users().scan(@{from: 1});"), "`store.Users.scan` gives a stream, and nobody reads it here") == "");
    CHECK(made("let x = store.held().at();") == "no error");              // no object: the run says so
    CHECK(made("let x = store.snapshot(@{at: 1}).users().find(@{id: 1}); let y = store.each(@{n: 1}).result();") == "no error");
    CHECK(rows(db, "select callee, kind, problem from reeve_calls where kind = 'service' order by 1") == "Snapshot.users|service|NULL\nUsers.find|service|NULL\neach|service|NULL\nsnapshot|service|NULL");
    CHECK(rows(db, "select distinct method from reeve_methods where service = 'store' order by 1") ==
          "Snapshot.at\nSnapshot.later\nSnapshot.users\nUsers.find\nUsers.scan\nat\neach\nheld\nnewest\npair\nsnapshot");
    CHECK(rows(db, "select reeve_service('store')::jsonb->'objects'->'acme.Users'->'find'") == R"({"gives": "text?", "takes": {"id": "i64"}})");
    CHECK(rows(db, "select reeve_service('bank', true)::jsonb ? 'objects'") == "f");
}

TEST_CASE("sql reeve services: a stub's objects", "[sql][reeve][services][objects]")
{
    const Reset reset;
    auto db = open_db();
    exec(db, Servers);
    const std::string body = R"(
pub task name(at: int, id: int) { return store.snapshot(@{at: $at}).users().find(@{id: $id}); }
pub task names(at: int) { let r = ""; for u in store.snapshot(@{at: $at}).users().scan(@{from: 3}) { r = "${r}${u.name},"; } return r; }
pub task same() { let s = store.snapshot(@{at: 4}); return store.at(@{of: $s}); }
pub task keep() { let all = @[${name(5, 1)}, ${names(3)}, ${same()}]; sql insert into kept values ($all); }
)";
    const auto tested = [&](const std::string& stub, const std::string& test) {
        const auto made = wrong(db, "create or replace module as $reeve$module m; use service store;" + body + "test \"t\" { stub store { " + stub + " } " + test + " }$reeve$");
        return made + "; " + rows(db, "select ok, error->>'message' from m.test()");
    };
    const std::string good = R"(
fn snapshot(q) { return @{at: fn() { return q.at; }, users: fn() { return @{
    find: fn(k) { return "u${k.id}@${q.at}"; },
    scan: fn(k) { return stream(@[@{id: 3, name: "u3@${q.at}"}, @{id: 4, name: "u4@${q.at}"}], 2); } }; }}; }
fn at(q) { return q.of.at(); }
)";
    const std::string all = "assert(name(5, 1) == \"u1@5\"); assert(names(3) == \"u3@3,u4@3,\"); assert(same() == 4);";
    for (const bool known: {false, true}) {
        INFO(known);
        if (known) CHECK(rows(db, "select reeve_service('store', true) is not null") == "t");
        CHECK(tested(good, all) == "no error; t|NULL");
    }
    // The same with the service (V1).
    exec(db, "create table kept(v jsonb); call m.keep()");
    CHECK(rows(db, "select v from kept") == R"(["u1@5", "u3@3,u4@3,", 4])");
    CHECK(Acme::session->objects.held() == 0);
    // A stub that does what the service cannot.
    CHECK(lacks(tested("fn snapshot(q) { return @{userz: fn() { return null; }}; }", all), "a `store.Snapshot` has no method `userz`") == "");
    CHECK(lacks(tested("fn snapshot(q) { return @{users: 5}; }", all), "an object of a stub is a document of functions") == "");
    CHECK(lacks(tested("fn snapshot(q) { return 5; }", all), "store.snapshot: ") == "");
    CHECK(lacks(tested("fn snapshot(q) { return @{at: fn() { return 1; }}; }", all), "the program calls `store.Snapshot.users`, and the object that the stub gave has no such function") == "");
    CHECK(lacks(tested("fn snapshot(q) { return @{users: fn() { return @{find: fn(k) { return 7; }}; }}; }", all), "store.Users.find: ") == "");
}
