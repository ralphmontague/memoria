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

// The functions of the rules' expressions (docs/datalog-circuit-design.md, 2). What works on
// words alone becomes a node of the dataflow; the rest needs the texts and the records, or can
// fail, and runs here, in the engine.

#pragma once

#include "rows.hpp"

#include <memoria/circuit/outside.hpp>
#include <memoria/circuit/records.hpp>
#include <memoria/ee/over.hpp>
#include <memoria/ee/values.hpp>
#include <memoria/flow/symbols.hpp>

#include <map>
#include <optional>
#include <regex>
#include <string>
#include <vector>

namespace memoria::circuit {

enum class Fn: uint8_t {
    eq, ne, lt, le, gt, ge,
    add, sub, mul, div, mod, pow, min, max, neg,
    band, bor, bxor, bshl, bshr, bshru, bnot,
    land, lor, lxor, lnot,
    cat, strlen, substr, ord, to_number, to_string, to_unsigned, to_float,
    match, contains, yes, no, not_,
    bits, lot,
    path, steps, len, up, common,
    pack, field,
    shown,          // set_value_text's
    range,          // several values; the last of its code
    both,           // of two conditions; no function of the language
    least, greatest,        // a row's level by the highest that it rests on and its own number (levels.hpp)
    onward,                 // and that of one without a number
    outside,        // one of who holds the circuit (Circuit::add_function)
};

std::optional<Fn> function_of(std::string_view name) noexcept;
std::string_view name_of(Fn fn) noexcept;

// A call: its arguments' registers, their kinds, its value's.
struct Call {
    Fn fn;
    ee::Kind result;
    std::vector<uint32_t> args;
    std::vector<ee::Kind> kinds;
    uint32_t outside{};      // which
};

// The patterns of `match` that were compiled; one that is none has nothing.
using Regexes = std::map<std::string, std::optional<std::regex>, std::less<>>;

// What the functions read, and make new ones in.
struct World {
    flow::Symbols symbols;
    Records records;
    ee::OverVector<OutsideFunction> outside;
    Regexes regexes{};
    Regexes* lent{};            // in place of its own, while there are some

    const std::regex* regex(std::string_view pattern);
};

// The calls as a Select's code, if all of them are its operations.
std::optional<std::vector<flow::SelectOp>> as_select(std::span<const Call> code);

// Rows of `columns` columns through the code: registers are the columns, then a call each. A row
// goes on unless a call fails (a division by 0, a text that is no number, a field of nil: such a
// match gives nothing) or `keep` is 0; for `range` as often as it has values. The calls after one that fails, or after
// a condition that is false, are not made.
class Function {
public:
    Function(size_t columns, std::vector<Call> code, std::optional<uint32_t> keep, std::vector<uint32_t> out);

    // `counted`: whose work the values of a `range` are, for a single row may have any number of them, and the texts that are made: one of
    // n bytes is as n / TEXT_A_ROW rows.
    static constexpr size_t TEXT_A_ROW = 16;
    Expected<Rows> run(const Rows& in, World& world, Runner& counted);

    // What a row fails by: a call that has no value for its arguments, or the comparison that is false, of
    // several the first. Nothing if it goes on.
    struct Failure {
        size_t call;
        std::vector<Word> args;
        bool no_value;
    };
    std::optional<Failure> failure(std::span<const Word> in, World& world);

private:
    size_t columns_;
    std::vector<Call> code_;
    std::optional<uint32_t> keep_;
    std::vector<uint32_t> out_;
    std::vector<Word> registers_, row_, args_;
    static constexpr uint8_t MUST = 1;   // a condition that `keep` is made of
    static constexpr uint8_t TEXT = 2;   // it may make a text
    std::vector<uint8_t> is_;            // the calls
};

}
