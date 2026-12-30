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

// A rule as the patterns it is matched by (docs/datalog-circuit-design.md, 2 and 6).

#pragma once

#include "aggregate.hpp"
#include "functions.hpp"

#include <memoria/ee/ir.hpp>
#include <memoria/ee/over.hpp>
#include <memoria/flow/node.hpp>
#include <memoria/flow/symbols.hpp>

#include <memoria/core/error.hpp>

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace memoria::circuit {

using flow::Word;

struct Column {
    enum Kind: uint8_t {
        key,          // at: the value's place in the token
        constant,     // at: among the edge's constants
        fresh,        // at: the value's place in the token that comes out
        same,         // at: an earlier column of this literal
        any,
    };
    Kind kind;
    uint32_t at{};
};

// What relations and functions are called where no number says it (docs/sql-datalog-views-design.md, 17).
struct Names {
    std::function<std::string(size_t relation)> relation;       // of the circuit
    std::function<std::string(size_t id)> outside;              // by the id that rules have
    std::function<std::string(uint32_t function)> function;
};

struct Pattern {
    enum Kind: uint8_t { match, absent, compute, head };
    Kind kind{};
    size_t width{};                       // the values of the token that comes
    size_t consts{};                      // an edge's constants that columns are equal to, or are
    size_t others{};                      // its other constants, after them: those of the code
    size_t relation{};                    // of a match, an absence, a head
    std::vector<Column> columns;          // a match's, for each of the relation's; a head's: key, constant, fresh
                                          // (`at` in `computed`); an absence's: key or constant
    size_t fresh{};                       // the values the relation's columns add to the token
    // What is computed then. Registers: b', the values (the fresh ones too), the other constants,
    // a register a call.
    std::vector<Call> code;
    std::optional<uint32_t> keep;         // a condition
    std::vector<uint32_t> computed;       // values that go on after the others

    bool reads() const noexcept { return kind == match || kind == absent; }
    size_t key_columns() const noexcept;
    size_t edge_consts() const noexcept { return consts + others; }
    size_t values() const noexcept { return width + fresh; }
    size_t values_out() const noexcept { return values() + computed.size(); }
    // Equal for equal patterns.
    std::string text() const;
    // The same in each circuit with the same rules.
    std::string text(const Names& names) const;
};
std::string text_by(const Aggregate& a, const Names& names);

// What an absence asks a relation: some of its columns, with those that must be equal. The
// rows cut to them are a relation of their own (unless all are asked and none is equal),
// which a rule keeps: cut(x, y) :- r(x, _, y, x).
struct Cut {
    size_t relation;
    std::vector<Column> columns;          // of the rule's literal: fresh, same or any
    size_t width;                         // the cut's columns
    bool at_once{};                       // asked of the rows that are there, whether they are all or not
    bool whole() const noexcept { return width == columns.size(); }
    std::string text() const;
};

struct PlanStep {
    Pattern pattern;                      // an absence's relation is its cut's, once it is known
    std::vector<Word> consts;
    std::optional<Cut> cut;               // an absence's
    // An aggregate is two steps, whose relations are the aggregate's, once they are known: a head
    // that asks for the token's group, and a match of the group's value.
    std::shared_ptr<const Aggregate> aggregate;
    bool aside{};                         // the steps after go on from the token before this one
};

// The rule's steps, the head's last. `file`: the text's name in errors.
// `relations`: the circuit's relations by the ids that rules have. A relation of the circuit's own
// has in a rule the id `own_id`.
using Relations = ee::OverVector<size_t>;
Expected<std::vector<PlanStep>> plan(const ee::Rule& rule, flow::Symbols& symbols, const Relations& relations);

constexpr int own_id(size_t relation) noexcept { return -2 - int(relation); }
inline size_t relation_by(int id, const Relations& relations) noexcept
{
    return id >= 0 ? relations[size_t(id)] : size_t(-2 - ptrdiff_t(id));
}

}
