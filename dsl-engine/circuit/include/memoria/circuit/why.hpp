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

// Why a row is there, and why another is not (docs/datalog-why-design.md, 3 and 4).

#include <memoria/ee/values.hpp>
#include <memoria/flow/batch.hpp>

#include <compare>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace memoria::circuit {

// A node of the tree. Its children come after it, in the order of the rule's conditions.
struct Reason {
    enum Kind: uint8_t {
        given,          // a row, from outside
        derived,        // a row, by `rule`; its children are what the rule's body met
        again,          // a row whose node is `same`
        absent,         // no row of the relation has these cells
        aggregate,      // a value; its children, `member`s, are some of the rows it is of
        member,         // a row of an aggregate's body; its children are what the body met
        deeper,         // a row that was not looked at further: a limit
        left,           // a row that no rule gives any more: what gave it went, and the recursion was cut before it came to the row
        // Of "why not":
        missing,        // what is asked for, some cells open; `what`: "no rules", "unfinished", or nothing. Its children:
        nearly,         // a rule, by `rule`; `more`: more than one condition is not met. Its children are conditions met, rows
                        // as `holds`, `absent` and `aggregate`, and the one that is not:
        holds,          // a row that is there
        lacks,          // no row has these cells; its children, `near`s, are rows that have all but one of them. Without a relation
                        // the value of an aggregate, `what`
        against,        // a row that is there and must not be; `what`: "less" or "greater", and so it is the one that is kept
        fails,          // a test, `what`, false for these cells; "=": what is computed and what it must be; "no ..": without a value
        near,
        // A machine's:
        cut,            // `relation` is not finished, and a rule that acts waits for it, or `may` or `gap` is met by it; `more`: the rule waits
        // Of a relation with a key (docs/deem-exceptions-design.md, 6), whose rows that are `derived` have in `what` the label of the rule:
        candidate,      // a row that `rule` gives, by the label `what`, and that is not there, or not for certain; its children:
        rival,          // a row with the same key, by `rule`; `what`: how their labels stand. `more`: it is in the way of the other one
    };
    Kind kind{};
    size_t parent{};
    std::optional<size_t> relation;                 // none: of an aggregate, or a member
    std::vector<std::optional<flow::Word>> cells;   // a row; of an absence what is asked; of an aggregate its group, its value,
                                                    // its witnesses; of a member the target and the witnesses
    std::vector<std::pair<size_t, size_t>> equal;   // of `lacks`: cells without a value that must be equal, as in r(x, x)
    uint64_t rule{};                                // the circuit's number
    size_t same{};
    std::string what;                               // an aggregate's name
    size_t witnesses{};                             // the last cells of an aggregate
    std::vector<ee::Kind> kinds;                    // of the cells that are of no relation
    // Of a machine: `+` or `-`, what a rule wishes, or what came or went. The rule's number is the machine's then, and a row
    // given is one that the step began with: from outside, or left by an earlier one.
    char change{};
    bool more{};                                    // an aggregate has members that are not shown; `missing`, rules
};

// `nodes[0]` is the row asked for. No row rests on itself.
struct Explanation {
    std::vector<Reason> nodes;
    uint64_t looked{};                              // rows looked at
    bool whole{true};                               // no `deeper` in it
    uint64_t unfit{};                               // rules whose heads have other constants
};

// What a step may do; none: as much as it wants.
struct Limits {
    std::optional<uint64_t> levels;                 // of a recursion
    std::optional<uint64_t> work;                   // the rows that its nodes put out
    explicit operator bool() const noexcept { return levels || work; }
};

// Why a step was refused, from the tables as they were where it stopped (docs/datalog-why-design.md, 7).
struct Diagnosis {
    enum Limit: uint8_t { levels, work };
    struct Growth {
        size_t relation;
        uint64_t before, rows;                      // before the step, and where it stopped
        char change{};                              // of a machine: `+` or `-`, what its rules wish
    };
    struct Grows {
        size_t relation, column;                    // a number that gets greater with each level, or a text longer
        bool less{};                                // or a number less
    };
    Limit limit{};
    uint64_t at{};                                  // its value
    uint64_t rows{};                                // that were put out until then
    std::vector<Growth> relations;                  // whose turn it was; of a recursion all its relations
    std::optional<uint64_t> level;                  // of a recursion: the one it came to
    std::vector<uint64_t> rules;                    // of a recursion those on the way below, else those that were at work
    std::vector<Grows> grows;                       // none of a recursion: its values are old ones, and only its rows are many
    Explanation way;                                // of a recursion: why a row of its last level is there; may be empty
};

struct Indexes;

struct WhyLimits {
    size_t nodes{1000};                             // no row is looked at further when there are so many
    size_t members{3};                              // of an aggregate; of rows that are near
    size_t rules{8};                                // that are nearest
    uint64_t rows{1'000'000};                       // looked at in all
    uint64_t few{16};                               // for so many no index is made for the question's time
    std::optional<size_t> unless{};                 // a relation of the circuit: rules that ask for a row of it that is not there are not told of
    // For an answer that the rows alone decide, whichever way they came (docs/deem-traces-design.md, 5): the order of two values of a
    // relation's column. Which derivation is told, and which members of an aggregate, goes by it.
    std::function<std::strong_ordering(size_t relation, size_t column, flow::Word a, flow::Word b)> order{};
    // Below a row by such a rule the rows of such relations are told and not looked at further: they are `deeper`.
    std::function<bool(uint64_t rule)> ends{};
    std::function<bool(size_t relation)> tells{};
    std::shared_ptr<Indexes> indexes{};             // that several questions share, with no step between them
};

}
