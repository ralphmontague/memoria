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

// Rules over what happens, with Deem's library: kb/event-rules.md.

#include <memoria/circuit/machine.hpp>
#include <memoria/deem/library.hpp>
#include <memoria/sql/datalog.hpp>

#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

using namespace memoria;

namespace {

constexpr const char* HOUSE = R"(
.use time
.use tree
.use precedent

.decl reads(m: symbol, t: number) event
.decl hot(m: symbol) state
+hot(m) :- reads(m, t), t > 90.
-hot(m) :- reads(m, t), t <= 90, hot(m).

// What has been hot for its limit; the limit is of the kind of thing, unless something nearer has its own.
.decl kind_of(m: symbol, k: symbol) input
.decl limit(k: symbol, seconds: number) input
.init t = tree.Tree<symbol>(kind_of)
.init limits = tree.Default<symbol, number>(t.within, t.depth, limit)
.init h = time.Held<symbol>(hot)
h.span(s) :- limit(_, s).

// What was done in the cases before decides, and where that is not enough somebody is asked.
.decl level(c: symbol, f: symbol, n: number) input
.decl favours(f: symbol, o: symbol) input
.decl decided(c: symbol, o: symbol) input
.decl open(c: symbol) state
+open(m) :- h.came(m, s), limits.value(m, s).
.init j = precedent.Precedent<symbol>(level, favours, decided, open)

.decl act(m: symbol, what: symbol) action
.decl ask(m: symbol) action
act(m, o) :- +open(m), j.outcome(m, o).
ask(m) :- +open(m), gap j.outcome(m, _).
)";

template<class T>
T must(Expected<T> v)
{
    if (!v) {
        std::cerr << to_string(v.error()) << "\n";
        std::exit(1);
    }
    if constexpr (!std::is_void_v<T>) return std::move(*v);
}

struct House {
    circuit::Machine m;
    sql::DatalogLibrary library = deem::library();

    // Declarations, rules and facts; the facts wait for the next step.
    void give(const std::string& text)
    {
        const auto program = must(sql::parse_datalog(text, "house.dl", &m.declared(), &library));
        must(m.declare(program));
        for (const auto& rule: program.rules) must(m.add(rule, program.file_of(rule.loc)));
    }

    // A step, and those that it leads to at once; what they hand out.
    std::vector<std::string> step(int64_t time)
    {
        std::vector<std::string> out;
        do {
            must(m.step(time));
            m.actions([&](size_t relation, std::span<const circuit::Word> row) {
                std::string s = m.declared().rels[relation].name;
                for (const auto cell: row) s += " " + std::string(m.symbols().text(cell));
                out.push_back(s);
            });
        }
        while (m.waiting());
        return out;
    }
};

void expect(const std::vector<std::string>& is, const std::vector<std::string>& to_be)
{
    for (const auto& s: is) std::cout << "  " << s << "\n";
    if (is != to_be) {
        std::cerr << "expected " << to_be.size() << " other actions\n";
        std::exit(1);
    }
}

}

int main()
{
    House h;
    h.give(HOUSE);
    h.give(R"(kind_of("oven", "appliance"). kind_of("lamp", "appliance"). kind_of("desk lamp", "lamp").
              limit("appliance", 600). limit("lamp", 60).
              favours("people away", "switch off"). favours("in use", "leave").
              level("last May", "people away", 2). decided("last May", "switch off").
              level("last June", "in use", 3). decided("last June", "leave").)");
    expect(h.step(0), {});

    // The desk lamp is a lamp: 60 seconds. Nobody is in, as last May.
    h.give(R"(level("desk lamp", "people away", 3). reads("desk lamp", 120). reads("oven", 200).)");
    expect(h.step(1000), {});
    if (h.m.wake() != 1060) return 1;       // whoever drives the machine sleeps till then
    expect(h.step(1060), {"act desk lamp switch off"});

    // The oven has 600. Somebody is out, and it is in use: no case before says what is to be done then.
    h.give(R"(level("oven", "people away", 1). level("oven", "in use", 1).)");
    expect(h.step(1600), {"ask oven"});

    // Why nothing was decided: which precedent it falls short of, and in what.
    const auto question = must(sql::parse_datalog(R"(j.follows("oven", "last May", _).)", "question", &h.m.declared()));
    const auto [relation, cells] = must(h.m.cells_of(question.rules.at(0), "question"));
    const auto told = must(h.m.why_not(relation, cells));
    if (told.nodes.empty()) return 1;

    // It is decided, and is a precedent from now on.
    h.give(R"(decided("oven", "switch off"). level("stove", "people away", 2). level("stove", "in use", 1). kind_of("stove", "appliance"). reads("stove", 95).)");
    expect(h.step(2000), {});
    expect(h.step(2600), {"act stove switch off"});
    return 0;
}
