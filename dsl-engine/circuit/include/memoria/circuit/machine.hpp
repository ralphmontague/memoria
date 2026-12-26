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

#pragma once

// Events, a state that rules change, actions, time and phases (docs/datalog-events-design.md): a
// loop around the circuit. Within a step everything is a function of the state and the events it
// began with; what the rules wish changed is seen from the next phase on, or from the next step.

#include <memoria/circuit/program.hpp>

#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace memoria::circuit {

class Machine {
public:
    using Row = std::vector<Word>;

    explicit Machine(const Options& options = {});

    // As Program's, and the phases. A relation's id here is its place among those declared;
    // `now(time: number)`, the step's time, is the first.
    Expected<void> declare(const ee::Program& more);
    const ee::Program& declared() const noexcept { return user_; }

    // As Program's; the rule names its phase. A fact of an event, a state or a timer is a change
    // from outside, for the next step.
    Expected<std::vector<Note>> add(ee::Rule rule, const std::string& file);
    Expected<void> remove(ee::Rule rule, const std::string& file);
    Expected<std::vector<Note>> check(ee::Rule rule, const std::string& file);

    // From outside, for the next step. An event's row or a timer's comes (+1) or, if it has not
    // been taken yet, goes again (-1). A state's row is there or not, whatever the rules wished
    // before. An input's is counted, as Circuit::change does.
    Expected<void> change(size_t relation, std::span<const Word> row, int weight);

    // Times do not go back. After an error of the circuit the machine is of no use.
    Expected<void> step(int64_t time);
    std::optional<int64_t> time() const noexcept { return time_; }

    // A relation's rows: of an event, an action or a derived one those of the last step; of a state
    // those the next step begins with; of a timer those that wait.
    void rows(size_t relation, const std::function<void(std::span<const Word>)>& fn) const;
    // What the last step hands out.
    void actions(const std::function<void(size_t relation, std::span<const Word>)>& fn) const;

    // The nearest time that a timer waits for.
    std::optional<int64_t> wake() const noexcept;
    // Whether a step at the time of the last one would have something to do: wishes, raised
    // events, timers that are due.
    bool waiting() const noexcept;

    flow::Symbols& symbols() noexcept { return program_.circuit().symbols(); }
    Records& records() noexcept { return program_.circuit().records(); }
    const Circuit& circuit() const noexcept { return program_.circuit(); }

private:
    // What a phase's rules wish of a relation, in relations of `program_`; an event has no `out`.
    struct Wish {
        size_t in;
        std::optional<size_t> out;
    };
    // What came and went of a relation of `program_` since the last step.
    struct Watch {
        size_t before, came, went;
        std::optional<size_t> begins_as;        // new: the relation whose rows count as seen
    };
    struct Known {
        size_t base{};                          // in program_, as the first phase reads it
        std::optional<size_t> waits;            // a timer's rows that no step has had yet
        std::map<size_t, Wish> wishes;          // by phase
        std::map<size_t, size_t> versions;      // as it is after a phase
        std::map<Row, bool> pending;            // for the next step: there, or not
        std::set<Row> taken_back;               // a state's, wished and then unsaid from outside: the wish may last
        std::vector<Row> alive;                 // an event's or a timer's, of the last step
        std::vector<Row> due;                   // a timer's, of the step that is being made
        std::set<uint64_t> filled_by, rested_on_by;     // rules, by our numbers
        std::set<uint64_t> read_later;          // the rules of later phases that read a state or an event
        std::map<size_t, uint64_t> readers;     // how many rules, by phase
        uint64_t lasting{};                     // of `filled_by`, those that are not momentary
        bool given{};                           // it has rows from outside
    };
    struct Kept {
        std::optional<ee::Rule> tree;           // as it was read; only of those in a `read_later`
        std::string place;
        size_t phase{}, head{};
        uint64_t times{1};
        bool on_event{};                        // it matches an event, a timer, `+r` or `-r`
        bool momentary{};
        std::set<size_t> rests_on, reads;       // derived relations that it matches; all that it reads
    };

    ee::Program user_;
    Program program_;
    std::vector<std::string> phases_{""};
    std::vector<Known> known_;
    std::map<size_t, Watch> watches_;           // by relation of program_
    std::map<size_t, size_t> fresh_;            // versions made since the last step: what was read before
    std::unordered_map<uint64_t, Kept> kept_;
    std::unordered_map<uint64_t, uint64_t> ours_;       // our numbers by the circuit's
    uint64_t last_{};
    std::set<std::pair<int64_t, std::pair<size_t, Row>>> timers_;
    std::optional<int64_t> time_;
    bool ok_{true};

    ee::RelKind kind(size_t relation) const noexcept { return user_.rels[relation].is; }
    const std::string& name(size_t relation) const noexcept { return user_.rels[relation].name; }
    const std::string& inner_name(size_t inner) const noexcept { return program_.declared().rels[inner].name; }
    std::string in_phase(const char* word, size_t phase) const;

    // Relations and rules of our own in the circuit.
    Expected<size_t> hidden(const std::string& name, const std::vector<ee::Attr>& attrs);
    Expected<void> own_rule(size_t head, std::vector<std::pair<size_t, bool>> body, int weight);
    Expected<size_t> seen(size_t relation, size_t phase);
    Expected<Watch> watched(size_t inner);
    Expected<Wish> wished(size_t relation, size_t phase);
    Expected<ee::Rule> translated(const ee::Rule& rule, size_t phase);
    Expected<void> translate(std::vector<ee::Literal>& body, size_t phase);
    Expected<void> translate(ee::Expr& e, size_t phase);

    // The checks, in the user's terms.
    Expected<Kept> look_at(const ee::Rule& rule, const std::string& file) const;
    bool momentary(size_t relation) const noexcept;
    bool momentary(const Kept& rule, const std::set<size_t>& but = {}) const;
    Expected<void> may_last(size_t relation, const std::string& why) const;
    void lasts(std::vector<size_t> relations);
    void settle(size_t relation);

    bool is_fact(const ee::Rule& rule) const;
    Expected<void> fact(const ee::Rule& rule, const std::string& file, int weight);
    Expected<Word> constant(const ee::Expr& e, const std::string& file);

    Expected<void> feed(int64_t time);
    void collect();
    bool there_after(const Known& k, const Row& row) const;
};

}
