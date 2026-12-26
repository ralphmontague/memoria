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

// SQL's rows as rows of the circuit (docs/sql-datalog-views-design.md, 13): a value is a word, a NULL a bit beside it, and equal rows
// are told apart by cells that say where they come from.

#pragma once

#include "../core/core.hpp"

#include <memoria/ee/values.hpp>
#include <memoria/flow/symbols.hpp>
#include <memoria/sql/value.hpp>

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace memoria::sql::views {

using flow::Word;

// What a cell of the type is to the circuit: integers, dates, times and booleans are numbers, floats their bits; all else is
// a symbol, of a string's own bytes or of a value's as a table's row has it.
ee::Kind cell_kind(const SqlType& t) noexcept;

// Whether the values of the two types are equal, under the collation, just when their cells are.
bool equal_as_cells(const SqlType& a, const SqlType& b, uint16_t coll) noexcept;

// Whether a value of `from` has the same cell as `to`: an integer made longer, a varchar a text.
bool same_cell(const SqlType& from, const SqlType& to) noexcept;

// Where NULLs are said to be: a bit of a cell, an unsigned number.
struct NullBit {
    size_t cell{};
    uint8_t bit{};
    bool operator==(const NullBit&) const = default;
};
inline constexpr size_t NULLS_A_CELL = 62;

// A relation of the circuit that has rows of SQL's.
struct Layout {
    struct Column {
        SqlType type;
        size_t cell{};
        std::optional<NullBit> null;             // none: it is never NULL
    };
    std::vector<Column> columns;
    std::vector<ee::Kind> kinds;                 // of all its cells
    size_t shown{};                              // the first cells: the columns' and their masks'
    std::vector<size_t> ids;                     // the cells that tell its rows apart: a RID, or all of a set's
    size_t group{};                              // the first cells that say which group a row is

    // The relation's cells for columns of these types, their NULLs' after them. Nothing tells its rows apart yet.
    static Layout of(std::span<const SqlType> types, const std::vector<bool>& nullable);
    // More columns, with masks of their own after them.
    void add(std::span<const SqlType> types, const std::vector<bool>& nullable);
    // Of a set: a row is its columns.
    void is_set();
};

class Cells {
public:
    explicit Cells(flow::Symbols& symbols): symbols_(symbols) {}

    Word word(const SqlType& t, const Value& v);
    // What a NULL's cell has. Its bit says that it is one: this is only to be met by few other values.
    Word null(ee::Kind k);
    // A word for the values that are equal to this one as SQL has it, under the collation: 1.0 and 1.00. NULL has one of its own.
    Word key(const Value& v, uint16_t coll);
    // Its string, if it has one, is good as long as the symbol is.
    Expected<Value> value(const SqlType& t, Word w) const;

    // The words of a row's columns and the masks behind them, the first of `out`: it is made as long as the relation is wide.
    template <typename ValueAt>
    void row(const Layout& l, std::vector<Word>& out, ValueAt&& value_at)
    {
        out.assign(l.kinds.size(), 0);
        for (size_t i = 0; i < l.columns.size(); i++) {
            const auto& c = l.columns[i];
            const Value& v = value_at(i);
            out[c.cell] = v.null ? null(l.kinds[c.cell]) : word(c.type, v);
            if (v.null && c.null) {
                out[c.null->cell] |= Word{1} << c.null->bit;
            }
        }
    }
    // The columns of a row.
    Expected<void> values(const Layout& l, std::span<const Word> cells, Row& out) const;

    flow::Symbols& symbols() noexcept { return symbols_; }

private:
    flow::Symbols& symbols_;
    std::vector<uint8_t> bytes_;
    std::string text_;
};

}
