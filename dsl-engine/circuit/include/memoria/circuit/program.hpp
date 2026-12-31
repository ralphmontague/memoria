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

// A program that changes (docs/datalog-program-design.md): the circuit with its names. Relations
// are declared and rules come and go while it runs; a rule that cannot be is refused and changes
// nothing, and one that can but looks wrong gets a note. It takes ee's trees, whatever the syntax
// they were read from.

#include <memoria/circuit/circuit.hpp>
#include <memoria/ee/ir.hpp>
#include <memoria/ee/over.hpp>
#include <memoria/ee/packed.hpp>

#include <functional>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace memoria::circuit {

// What to know of a rule that is taken all the same.
struct Note {
    enum Kind: uint8_t {
        unfilled,       // it reads a relation that has no rule, no fact, and is no input
        unread,         // it fills a relation that no rule reads and that is no output
        repeated,       // it is there already
        product,        // nothing joins two parts of its body
    };
    Kind kind;
    std::string text;   // "file:line:column: ..."
    size_t relation{};  // of the first two: the one that is said to be so
};

class Program {
public:
    explicit Program(const Options& options = {});
    // As Circuit's: `base` is frozen, and outlives it.
    static Program on(const Program& base);
    Expected<void> freeze() { return circuit_.freeze(); }

    // The relations, records and ADTs of what was read; its rules are not looked at. A relation's
    // id here is its place among all that were declared, `declared().find_rel(name)`.
    Expected<void> declare(const ee::Program& more);
    const ee::Program& declared() const noexcept { return program_; }

    // A rule for the next step, or a fact written as one, as it was read; `file` is its text's
    // name in messages. An error refuses it: then nothing has changed.
    Expected<std::vector<Note>> add(ee::Rule rule, const std::string& file);
    // One such rule less. The names of its variables do not matter.
    Expected<void> remove(ee::Rule rule, const std::string& file);
    // What `add` would say.
    Expected<std::vector<Note>> check(ee::Rule rule, const std::string& file);

    // The notes that hold now, for the program as it is. By the relations and the rules
    // with notes of their own, not by all the rules.
    std::vector<Note> notes() const;

    // How a relation is called in what is said of a circle; its own name if there is none, or this gives nothing.
    void set_names(std::function<std::string(size_t relation)> names) { names_ = std::move(names); }
    // What is said below a circle through negations alone, of the relations on it.
    void set_advice(std::function<std::string(const std::vector<size_t>& circle)> advice) { advice_ = std::move(advice); }

    // Whether `add` looks for notes, that a rule is there already apart. A machine has its own.
    void set_told(bool told) noexcept { told_ = told; }
    // A note of a relation that nothing fills names those near to it in a program of so many relations at most.
    static constexpr size_t MANY = 10'000;

    // What the last `add` or `remove` that was taken came to.
    const RuleChange& last() const noexcept { return last_; }
    // Of other rules, by the last `add` or `remove`: Circuit::renumbered(). One may have the number that another of them had.
    const std::vector<std::pair<uint64_t, uint64_t>>& renumbered() const noexcept { return renumbered_; }
    // The rules there are.
    size_t rules() const noexcept { return rules_.size(); }

    Expected<void> step() { return circuit_.step(); }
    // Facts, rows and changes; relations by their ids. Its rules are changed here only.
    Circuit& circuit() noexcept { return circuit_; }
    const Circuit& circuit() const noexcept { return circuit_; }

private:
    enum class How: uint8_t { plain, aggregated, negated };

    struct Read {
        uint32_t relation: 30;
        How how: 2;
    };
    struct Known {
        uint32_t file{};                        // of files_
        ee::Place loc;                          // the first one's, if it was added more than once
        uint32_t head{};
        uint64_t times{};
        ee::Few<Read, 2> reads;                 // each relation once, the most of its hows
    };
    struct Relation_ {
        ee::OverIds filled_by, read_by;                 // rules

        static Relation_ on(const Relation_& base)
        {
            return {ee::OverIds::on(base.filled_by), ee::OverIds::on(base.read_by)};
        }
    };

    ee::Program program_;
    Circuit circuit_;
    std::function<std::string(size_t)> names_;
    std::function<std::string(const std::vector<size_t>&)> advice_;
    ee::OverVector<Relation_> relations_;
    ee::OverFlat<Known> rules_;                         // by the circuit's numbers
    ee::OverMap<uint64_t, std::vector<Note>> products_;
    ee::OverVector<std::string> files_;
    ee::OverMap<std::string, uint32_t, std::less<>> file_ids_;
    RuleChange last_;
    bool told_ = true;
    std::vector<std::pair<uint64_t, uint64_t>> renumbered_;
    void renumber();
    ee::OverSet<size_t> suspects_;                      // the relations read by some rule and filled by none, or the reverse

    Program(ee::Program program, Circuit circuit): program_(std::move(program)), circuit_(std::move(circuit)) {}

    std::string place(uint32_t file, ee::Loc loc) const;
    std::string circle(const Known& rule) const;
    void suspect(size_t relation);
    void note(size_t relation, bool filled, const Known& rule, std::vector<Note>& out) const;
    static ee::Few<Read, 2> reads_of(const ee::Rule& rule);
};

}
