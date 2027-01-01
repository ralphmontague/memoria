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

// What a step of an actor of Reeve costs (docs/reeve-actors-design.md, 10): entries given to bodies
// on one thread, without a shard and a store around them. The shard's own part: actors_bench.
//
// usage: reeve_actor_bench [entries] [actors] [event]
//
// With an event only that is given, 2 * entries times, and no actors but one: for `perf stat -e instructions:u`, two runs of
// different lengths and their difference.

#include <memoria/sql/database.hpp>
#include <memoria/sql/errors.hpp>

#include "../dsl-engine/sql/lib/reeve/actor_body.hpp"
#include "../dsl-engine/sql/lib/reeve/ast.hpp"
#include "../dsl-engine/sql/lib/reeve/vm.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <map>
#include <print>

namespace memoria::sql::session_impl {
Expected<std::unique_ptr<Bench>> make_bench(std::string_view setup);
}

using namespace memoria;
using namespace memoria::sql;

namespace {

constexpr std::string_view Text = R"(
module m;
actor a {
    event nothing(n: int);
    event handled(n: int);
    event ruled(n: int);
    event both(id: int, sum: numeric);
    state open(id: int, sum: numeric);
    state seen(n: int);
    timer remind(at: timestamptz, id: int);
    on handled(n) { sql delete from seen; sql insert into seen values ($n); }
    on both(id, sum) {
        if exists(sql select 1 from open where id = $id) { sql delete from open where id = $id; }
        sql insert into open values ($id, $sum);
        reply(value(sql select sum(sum) from open));
    }
    rules {
        -seen(m) :- ruled(_), seen(m).
        +seen(n) :- ruled(n).
        letter(i) :- remind(_, i), open(i, _).
    }
    do letter(id: int) retry 3 { }
}
)";
// The rules of `ruled` come as a text: `taught` is an entry that they do, `learnt` one that brings another text in the place of the last.
constexpr std::string_view Learns = R"(
module m;
actor a {
    event learnt(t: text);
    event taught(n: int);
    state seen(n: int);
    rules {
        +sys_program("r", t) :- learnt(t).
        -sys_program("r", t) :- learnt(u), sys_program("r", t), t != u.
    }
}
)";
std::string rules(int n) { return std::format("-seen(m) :- taught(_), seen(m).\n+seen(n) :- taught(n), n != {}.", 1000 + n); }

using Clock = std::chrono::steady_clock;
double us(Clock::time_point from) { return std::chrono::duration<double, std::micro>(Clock::now() - from).count(); }
long resident_kb()
{
    std::ifstream f("/proc/self/statm");
    long all = 0, now = 0;
    f >> all >> now;
    return now * 4;
}

template <class T>
T must(Expected<T> r)
{
    if (!r) {
        std::println(stderr, "{}\n{}", sql_message(r.error()), sql_context(r.error()));
        std::exit(1);
    }
    if constexpr (!std::is_void_v<T>) return std::move(*r);
}

class MapShelf final: public circuit::Shelf {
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

}

int main(int argc, char** argv)
{
    const int entries = argc > 1 ? std::atoi(argv[1]) : 5000, many = argc > 2 ? std::atoi(argv[2]) : 2000;
    const std::string_view only = argc > 3 ? argv[3] : "";
    const bool learns = only == "learnt" || only == "taught";
    const auto Module = learns ? Learns : Text;
    auto outer = must(session_impl::make_bench(""));
    std::shared_ptr<reeve::ActorBench> bench;
    auto t = Clock::now();
    must(outer->run(1, 0, {}, [&](Ctx& ctx, Storage&) -> Expected<void> {
        const auto parsed = reeve::parse_module(Module);
        if (!parsed.module) return Unexpected(sql_error("42601", parsed.errors.at(0).what));
        reeve::Run run(ctx);
        LOGOS_TRY(auto kind, reeve::make_kind(run, reeve::compile(parsed.module, std::string(Module)), 0));
        std::println("a kind: {:.0f} us", us(t));
        t = Clock::now();
        LOGOS_TRY(bench, reeve::make_bench(*ctx.session, std::move(kind)));
        std::println("a bench: {:.0f} us", us(t));
        return {};
    }));

    auto id = [](int i) { return std::format("00000000-0000-0000-0000-{:012}", i); };
    int64_t now = 1'000'000'000'000;
    uint64_t number = 0;
    auto give = [&](reeve::ActorBody& b, const char* event, std::vector<reeve::Val> args) {
        const auto bytes = must(reeve::message(reeve::ToBody(reeve::EventMessage{b.self_id(), "m", event, 1, std::move(args)})));
        std::vector<actors::Message> out;
        must(b.take({++number, now += 1000, false, bytes}, out));
    };
    auto whole = [](int64_t i) { return reeve::Val::of_int(i); };

    reeve::ActorBody one(bench, id(0));
    must(one.begin());
    if (learns) give(one, "learnt", {reeve::Val::of_text(rules(0))});
    for (const bool warm: {false, true}) {
        for (const char* event: {"nothing", "handled", "ruled", "both", "taught", "learnt"}) {
            if (only.empty() ? std::string_view(event).ends_with("t") : only != event) continue;
            t = Clock::now();
            for (int i = 0; i < entries; i++) {
                std::vector<reeve::Val> args{only == "learnt" ? reeve::Val::of_text(rules(i % 100 + 1)) : whole(i % 100)};
                if (std::string_view(event) == "both") args.push_back(whole(i));
                give(one, event, std::move(args));
            }
            if (warm) std::println("an entry, {:8} {:.1f} us", event, us(t) / entries);
        }
    }

    if (!only.empty()) return 0;

    // Many of them with ten rows each, kept and opened again.
    std::vector<std::unique_ptr<reeve::ActorBody>> all;
    std::vector<MapShelf> shelves(size_t(many), MapShelf{});
    const long before = resident_kb();
    for (int i = 0; i < many; i++) {
        auto& b = *all.emplace_back(std::make_unique<reeve::ActorBody>(bench, id(i + 1)));
        must(b.open(shelves[size_t(i)]));
        for (int n = 0; n < 10; n++) give(b, "both", {whole(n), whole(i)});
    }
    size_t told = 0;
    for (const auto& b: all) told += b->bytes();
    std::println("an actor awake with 10 rows: {:.1f} KB, {:.1f} by what it tells", double(resident_kb() - before) / many, double(told) / 1024 / many);
    t = Clock::now();
    for (int i = 0; i < entries; i++) give(*all[size_t(i) * 7919 % size_t(many)], "both", {whole(i % 10), whole(i)});
    std::println("an entry, both, among {} actors: {:.1f} us", many, us(t) / entries);
    size_t bytes = 0;
    for (int i = 0; i < many; i++) {
        must(all[size_t(i)]->write(shelves[size_t(i)]));
        all[size_t(i)]->done(true);
        for (const auto& [n, v]: shelves[size_t(i)].values) bytes += v.size();
    }
    t = Clock::now();
    all.clear();
    std::println("putting one away: {:.1f} us, {} bytes on the shelf", us(t) / many, bytes / size_t(many));
    t = Clock::now();
    for (int i = 0; i < many; i++) {
        auto& b = *all.emplace_back(std::make_unique<reeve::ActorBody>(bench, id(i + 1)));
        must(b.open(shelves[size_t(i)]));
    }
    std::println("opening one with 10 rows: {:.1f} us", us(t) / many);
    return 0;
}
