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

// Rule machines as actors (docs/actors-shard-design.md, 7).

#include <memoria/actors/machine_body.hpp>
#include <memoria/actors/shard.hpp>
#include <memoria/sql/datalog.hpp>

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include "seeds.hpp"

#include <filesystem>
#include <format>
#include <random>
#include <set>

#include <unistd.h>

using namespace memoria;
using namespace memoria::actors;
using Catch::Matchers::ContainsSubstring;
namespace fs = std::filesystem;

namespace {

template <typename T>
T must(Expected<T> v)
{
    if (!v) FAIL(v.error().message());
    if constexpr (!std::is_void_v<T>) return std::move(*v);
}
template <typename T>
std::string message_of(const Expected<T>& v) { return v ? std::string("no error") : std::string(v.error().message()); }

std::shared_ptr<const circuit::MachineType> type_of(const std::string& text)
{
    const auto program = sql::parse_datalog(text, "actor.dl");
    if (!program) FAIL(std::string(program.error().message()));
    auto m = std::make_unique<circuit::Machine>();
    must(m->declare(*program));
    for (const auto& r: program->rules) must(m->add(r, "actor.dl"));
    return must(circuit::MachineType::make(std::move(m)));
}

// A shop's clerk: orders that wait for their payment, a partner who is told of the paid ones, a reminder, a sum by client.
const char* const CLERK = R"(
.decl self(n: number)
.decl placed(id: number, client: symbol, amount: float) event
.decl paid(id: number) event
.decl partner(who: number) event
.decl shipped(from: number, id: number) event
.decl open(id: number, client: symbol, amount: float) state
.decl ships(who: number) state
.decl remind(at: number, id: number) timer
.decl total(client: symbol, amount: float) state
.decl ship(to: number, from: number, id: number) action
.decl letter(client: symbol, id: number) action
.decl done(id: number) state
+ships(w) :- partner(w).
+open(i, c, a) :- placed(i, c, a).
+remind(t + 10, i) :- placed(i, _, _), now(t).
-open(i, c, a) :- paid(i), open(i, c, a).
+total(c, a) :- paid(i), open(i, c, a), !total(c, _).
-total(c, b), +total(c, a + b) :- paid(i), open(i, c, a), total(c, b).
ship(w, s, i) :- paid(i), open(i, _, _), ships(w), self(s).
letter(c, i) :- remind(_, i), open(i, c, _).
+done(i) :- shipped(_, i).
)";

Maker maker_of(std::shared_ptr<const MachineKind> kind)
{
    return [kind = std::move(kind)](std::string_view type, uint64_t actor) -> Expected<std::unique_ptr<Body>> {
        if (type != "clerk") return make_error(ErrorCode::NOT_FOUND, "there is no type `{}`", type);
        return MachineKind::body(kind, actor);
    };
}

// The rows of an actor's relations, as text.
std::set<std::string> told(Shard& shard, uint64_t actor)
{
    std::set<std::string> all;
    must(shard.look(actor, [&](Body& b) {
        auto& m = *machine_of(b);
        const auto& p = m.declared();
        for (size_t i = 0; i < p.rels.size(); i++) {
            if (p.rels[i].is != ee::RelKind::state && p.rels[i].is != ee::RelKind::timer) continue;
            m.rows(i, [&](std::span<const circuit::Word> row) {
                std::string s = p.rels[i].name;
                for (size_t c = 0; c < row.size(); c++) {
                    const auto k = p.rels[i].attrs[c].kind;
                    s += k == ee::Kind::symbol ? std::format(" {}", m.symbols().text(row[c]))
                       : k == ee::Kind::float_ ? std::format(" {}", flow::real_of_word(row[c])) : std::format(" {}", flow::int_of_word(row[c]));
                }
                all.insert(std::move(s));
            });
        }
    }));
    return all;
}

Bytes one(std::string_view event, ValueRow row) { return message(event, std::vector<ValueRow>{std::move(row)}); }

}

TEST_CASE("clerks: messages, timers, what goes out", "[machine_body]")
{
    const fs::path dir = fs::temp_directory_path() / std::format("memoria-clerks-{}", ::getpid());
    fs::remove_all(dir);
    fs::create_directories(dir);
    MachineKind::Settings of;
    of.sends = {{"ship", "shipped"}};
    const auto kind = must(MachineKind::make(type_of(CLERK), of));
    const std::string path = dir / "shard";
    auto shard = must(Shard::open(path, {}, maker_of(kind)));
    const uint64_t a = must(shard->make("clerk")), b = must(shard->make("clerk"));
    must(shard->send(a, one("partner", {int64_t(b)})));
    must(shard->send(a, message("placed", std::vector<ValueRow>{{int64_t(1), "ann", 2.5}, {int64_t(2), "bob", 4.0}})));
    must(shard->turn(100));
    CHECK(shard->wake() == 110);
    must(shard->send(a, one("paid", {int64_t(1)})));
    must(shard->turn(101));
    CHECK(told(*shard, a) == std::set<std::string>{std::format("ships {}", int64_t(b)), "open 2 bob 4", "total ann 2.5", "remind 110 1", "remind 110 2"});
    CHECK(told(*shard, b) == std::set<std::string>{"done 1"});
    // Closed in between, it wakes in time.
    shard.reset();
    shard = must(Shard::open(path, {}, maker_of(kind)));
    must(shard->turn(105));
    CHECK(shard->wake() == 110);
    must(shard->turn(112));
    std::vector<std::string> out;
    must(shard->outgoing(0, [&](const Shard::Out& o) {
        CHECK(o.from == a);
        CHECK(o.to == OUTSIDE);
        const auto m = must(read_message(o.bytes));
        for (const auto& row: m.rows) out.push_back(std::format("{} {} {}", m.event, std::get<std::string>(row[0]), std::get<int64_t>(row[1])));
        return true;
    }));
    CHECK(out == std::vector<std::string>{"letter bob 2"});

    // What it cannot take is refused with a reason, and leaves nothing.
    const auto before = told(*shard, a);
    must(shard->send(a, one("payed", {int64_t(1)})));
    must(shard->send(a, one("open", {int64_t(1), "x", 1.0})));
    must(shard->send(a, one("paid", {"one"})));
    must(shard->send(a, one("paid", {})));
    must(shard->send(a, {1, 2, 3}));
    must(shard->turn(113));
    std::vector<std::string> why;
    must(shard->refused([&](const Shard::Refused& r) {
        CHECK(r.actor == a);
        why.emplace_back(r.why);
        return true;
    }));
    CHECK(why == std::vector<std::string>{"the actor has no event `payed`", "the actor has no event `open`", "`id` of `paid` is a number, and the message has a symbol",
                                          "`paid` has 1 attributes, and the message 0", "the message is not one of an event with rows"});
    CHECK(told(*shard, a) == before);
    must(shard->keep());
    shard.reset();
    shard = must(Shard::open(path, {}, maker_of(kind)));
    CHECK_FALSE(shard->busy());
    CHECK(told(*shard, a) == before);
    shard.reset();
    fs::remove_all(dir);
}

TEST_CASE("clerks closed at any moment are those that were not (B2)", "[machine_body]")
{
    const fs::path dir = fs::temp_directory_path() / std::format("memoria-clerks2-{}", ::getpid());
    fs::remove_all(dir);
    fs::create_directories(dir);
    MachineKind::Settings of;
    of.sends = {{"ship", "shipped"}};
    size_t opens = 0, states = 0;
    for (const uint64_t seed: seeds(50)) {
        INFO("seed " << seed);
        of.state.least = seed % 3 ? 500 : 1 << 20;
        const auto kind = must(MachineKind::make(type_of(CLERK), of));
        // One shard is never closed; the other one is, and has few actors in memory. Their actors do not send to each other in circles, so each gets
        // its entries in the same order in both.
        Shard::Settings settings;
        std::unique_ptr<Shard> calm = must(Shard::open(dir / std::format("calm{}", seed), settings, maker_of(kind)));
        settings.keep_entries = 1 + seed % 7;
        settings.loaded = seed % 3;
        const std::string path = dir / std::format("shard{}", seed);
        std::unique_ptr<Shard> shard = must(Shard::open(path, settings, maker_of(kind)));
        std::vector<uint64_t> actors;
        for (int i = 0; i < 5; i++) {
            actors.push_back(must(calm->make("clerk")));
            REQUIRE(must(shard->make("clerk")) == actors.back());
        }
        std::mt19937_64 dice(seed);
        int64_t now = 0;
        for (int i = 0; i < 80; i++) {
            now += int64_t(dice() % 4);
            for (uint64_t n = 1 + dice() % 3; n > 0; n--) {
                const uint64_t a = actors[dice() % 4];
                const int64_t id = int64_t(dice() % 12);
                const Bytes m = dice() % 9 == 0 ? one("partner", {int64_t(actors[4])}) : dice() % 2 ? one("paid", {id})
                              : one("placed", {id, std::format("client{}", dice() % 3), double(id) / 2});
                must(calm->send(a, m));
                must(shard->send(a, m));
            }
            must(calm->turn(now));
            must(shard->turn(now));
            if (dice() % 4 == 0) {
                states += shard->stats().states;
                shard.reset();
                shard = must(Shard::open(path, settings, maker_of(kind)));
                opens++;
            }
            if (i % 8 == 7) {
                must(calm->turn(now));
                must(shard->turn(now));
                for (const uint64_t a: actors) CHECK(told(*calm, a) == told(*shard, a));
            }
        }
        const auto out_of = [&](Shard& s) {
            std::vector<std::pair<uint64_t, Bytes>> all;
            must(s.outgoing(0, [&](const Shard::Out& o) { all.emplace_back(o.from, Bytes(o.bytes.begin(), o.bytes.end())); return true; }));
            std::ranges::stable_sort(all, {}, [](const auto& e) { return e.first; });
            return all;
        };
        const auto letters = out_of(*calm);
        CHECK(letters.size() > 5);
        CHECK(letters == out_of(*shard));
    }
    CHECK(opens > 100);
    CHECK(states > 100);
    fs::remove_all(dir);
}

TEST_CASE("an actor that does not come to rest is stopped", "[machine_body]")
{
    const fs::path file = fs::temp_directory_path() / std::format("memoria-restless-{}", ::getpid());
    fs::remove(file);
    MachineKind::Settings of;
    of.steps = 20;
    const auto kind = must(MachineKind::make(type_of(".decl go(n: number) event\n.decl at(n: number) state\n"
                                                     "+at(n) :- go(n).\n-at(n), +at(n + 1) :- at(n), n > 0.\n"), of));
    auto shard = must(Shard::open(file, {}, maker_of(kind)));
    const uint64_t a = must(shard->make("clerk"));
    must(shard->send(a, one("go", {int64_t(-3)})));
    must(shard->send(a, one("go", {int64_t(1)})));
    must(shard->send(a, one("go", {int64_t(-4)})));
    must(shard->turn(1));
    std::vector<std::string> why;
    must(shard->refused([&](const Shard::Refused& r) { why.push_back(std::format("{}: {}", r.entry, r.why)); return true; }));
    CHECK(why == std::vector<std::string>{"2: after 20 steps the actor has not come to rest"});
    CHECK(told(*shard, a) == std::set<std::string>{"at -3", "at -4"});
    shard.reset();
    fs::remove(file);
}

TEST_CASE("what a kind of actors sends is looked at when it is made", "[machine_body]")
{
    const auto type = type_of(".decl e(n: number) event\n.decl a(name: symbol) action\n.decl b(n: number) action\na(\"x\") :- e(_).\nb(n) :- e(n).\n");
    const auto refused = [&](std::map<std::string, std::string> sends) {
        MachineKind::Settings of;
        of.sends = std::move(sends);
        return message_of(MachineKind::make(type, of));
    };
    CHECK(refused({{"b", "e"}}) == "no error");
    CHECK_THAT(refused({{"e", "e"}}), ContainsSubstring("`e` is to send `e`, and the program has no action of this name"));
    CHECK_THAT(refused({{"a", "e"}}), ContainsSubstring("its first attribute is not a number, that of an actor"));
}
