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

// A circuit's tables and texts as values on a shelf (docs/sql-datalog-views-design.md, 17): sorted
// runs that never change, each written once. The views' keeper and a machine's state both have them.

#pragma once

#include <memoria/circuit/circuit.hpp>
#include <memoria/circuit/packed.hpp>
#include <memoria/circuit/shelf.hpp>
#include <memoria/flow/arrangement.hpp>

#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

namespace memoria::circuit {

// Rows sorted, each once: the columns one after another, then the weights.
struct SortedRows {
    size_t rows{}, columns{};
    std::vector<flow::Word> cells{};

    const flow::Word* weights() const noexcept { return cells.data() + rows * columns; }
    Expected<flow::Batch> batch() const;
    // Of rows as they come, `weights` a word each; those that cancel out leave. `poll` is asked every some thousands of rows, and its
    // error ends it.
    static Expected<SortedRows> of(size_t columns, std::span<const flow::Word> rows, std::span<const int64_t> weights,
                                   const std::function<Expected<void>()>& poll = {});
};

// Whether the rows of its runs come to nothing.
bool cancels_out(const flow::Arrangement& a);

// What a shelf has of tables.
struct SavedTables {
    struct Run {
        uint64_t number, rows, bytes;
    };
    struct Table {
        Name name;
        size_t columns{};
        std::vector<Run> runs{};
    };
    std::vector<Table> tables{};
    uint64_t bytes{};                            // of the runs

    // In a directory.
    void write(PackWriter& w) const;
    void read(PackReader& r);
    // By their names; nothing if two have one.
    std::optional<std::unordered_map<std::string, uint32_t>> by_name() const;
    static std::string key(const Name& n) { return {reinterpret_cast<const char*>(&n), sizeof(n)}; }

    // A table's runs, with the numbers they had. Nothing: one cannot be read, and `broken` is its number.
    Expected<std::optional<flow::Arrangement>> rows(Shelf& shelf, uint64_t kind, size_t table, uint64_t& broken) const;
};

// Tables that go to a shelf: a run that it has already is not written again.
class TablesWriter {
public:
    // `had`: what it has; without it, it has none.
    TablesWriter(Shelf& shelf, uint64_t kind, const SavedTables* had);

    // The table's place among those written. The newest rows, which are of no run yet, go to `young`.
    Expected<uint32_t> add(const Name& name, const flow::Arrangement& a, const std::function<void(uint32_t table, flow::BatchView rows)>& young);
    // All that there are. What the shelf has besides goes.
    Expected<SavedTables> done();

private:
    Shelf& shelf_;
    uint64_t kind_;
    std::unordered_map<uint64_t, SavedTables::Run> had_;
    SavedTables now_;
};

// The two tables of texts that a circuit has: 0 its symbols, 1 its records.
flow::Symbols& texts_of(Circuit& c, size_t table) noexcept;
// A text by its number, or that there is none.
void put_text(PackWriter& w, const flow::Symbols& s, flow::Word number);

constexpr size_t PIECE_TEXTS = 256;
constexpr uint64_t text_piece(size_t table, uint64_t piece) noexcept { return uint64_t(table) << 48 | piece; }
// All of them, or the pieces told.
Expected<void> put_texts(Shelf& shelf, uint64_t kind, Circuit& c, size_t table, const std::set<uint64_t>* pieces);
// False: one cannot be read.
Expected<bool> read_texts(Shelf& shelf, uint64_t kind, size_t table, std::map<flow::Word, std::string>& to);

}
