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

// SQL's expressions as functions of the circuit (docs/sql-datalog-views-design.md, 13): the row engine evaluates them, called for
// the words of a row.

#pragma once

#include "cells.hpp"

#include "../analyze/bound.hpp"
#include "../exec/exec.hpp"

#include <memoria/circuit/circuit.hpp>

#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace memoria::sql::views {

class Scalars {
public:
    // A column of the row that an expression is over, the columns numbered from 0: the function's argument of that number is its
    // cell. `null`: the argument that is its mask.
    struct Column {
        SqlType type;
        std::optional<NullBit> null;
    };
    enum class Gives: uint8_t {
        truth,           // 1 where it is true, else none: a condition
        cell,            // its cell, whatever a NULL's is
        cell_or_none,    // the same, of a NULL none
        key,             // Cells::key, of a NULL none
        key_or_null,     // the same, a NULL's too
    };

    // `views`: how a view is called in an error's context.
    Scalars(circuit::Circuit& c, std::function<std::string(uint64_t view)> views): circuit_(c), cells_(c.symbols()), views_(std::move(views)) {}
    Scalars(const Scalars&) = delete;

    // The circuit's function that gives this of `e`. `keeps`: what its constants are in. Two views with one expression have one
    // function.
    Expected<size_t> function(Gives gives, const SExpr& e, std::vector<Column> row, const std::shared_ptr<const void>& keeps, uint64_t view);

    // The NULL bits of a row's columns, as a mask.
    struct Bit {
        uint8_t bit{};
        std::optional<NullBit> from;             // a bit of an argument; else
        size_t function{};                       // one of `function`'s, a cell's: whether that is of a NULL,
        std::vector<size_t> args;                // for these arguments
    };
    size_t mask(std::vector<Bit> bits, Word always);

    // Its first argument, or if this bit of the second is set the word; equal keys, equal words.
    size_t instead(uint8_t bit, const std::string& key, std::function<Word()> word);

    // A numeric's cell as a Datalog program has it: 1.0 and 1.00 have one. A NULL's, by this bit of the second argument, as it is.
    size_t trimmed(std::optional<uint8_t> null);

    // The view is gone.
    void forget(uint64_t view);

    // Expressions are evaluated while one of these is there: for the statement that has the store.
    class Running {
    public:
        Running(Scalars& s, StoreAccess& st);
        ~Running() { s_.ctx_.reset(); }
        Running(const Running&) = delete;

    private:
        Scalars& s_;
    };

    Cells& cells() noexcept { return cells_; }
    // Of the statement that runs.
    Ctx& context() noexcept { return *ctx_; }
    TextPool& pool() noexcept { return pool_; }
    // The error of an expression of these views.
    Unexpected failed(const Error& e, const std::set<uint64_t>& views) const;

private:
    struct Code {
        Gives gives{};
        BExprP expr;
        SqlType type;
        std::vector<Column> row;
        std::shared_ptr<const void> keeps;
        std::set<uint64_t> views;
        Row values;
        // The last call: a mask asks for the same one again.
        uint64_t round{};
        std::vector<Word> asked;
        Word word{};
        bool null{};
    };

    circuit::Circuit& circuit_;
    Cells cells_;
    std::function<std::string(uint64_t)> views_;
    std::map<std::string, size_t> numbers_;      // by the expression's text and its arguments
    std::map<size_t, std::shared_ptr<Code>> codes_;
    TextPool pool_;
    std::vector<Value> no_params_;
    std::optional<Ctx> ctx_;
    uint64_t round_{};                           // symbols' numbers are good within one

    Expected<void> run(Code& c, std::span<const Word> args);
    Expected<bool> call(Code& c, std::span<const Word> args, Word& out);
};

}
