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

// The incremental views' circuit in the store (docs/sql-datalog-views-design.md, 17): its tables as
// runs, each written once, and a journal of what commits added since; texts by their numbers.

#pragma once

#include "../storage/storage.hpp"

#include <memoria/circuit/circuit.hpp>
#include <memoria/flow/arrangement.hpp>

#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

namespace memoria::sql::views {

// Rows sorted, each once: the columns one after another, then the weights.
struct SortedRows {
    size_t rows{}, columns{};
    std::vector<flow::Word> cells;

    const flow::Word* weights() const noexcept { return cells.data() + rows * columns; }
    Expected<flow::Batch> batch() const;
    // Of rows as they come, `weights` a word each; those that cancel out leave.
    static SortedRows of(size_t columns, std::span<const flow::Word> rows, std::span<const int64_t> weights);
};

class StoredState {
public:
    // What the circuit is over: when it is another, the state is not used.
    struct Over {
        std::map<std::string, std::vector<uint64_t>> leaves{};       // the tables with rows of each relation from outside, by its key
        std::map<uint64_t, Hash128> marks{};     // of those, and of the views
    };
    // A table beside the circuit's: a view's rows with their RIDs.
    struct Beside {
        circuit::Name name;
        const flow::Arrangement* rows;
    };
    struct Added {
        circuit::Name name;
        SortedRows rows;
    };

    // ---- Reading

    // The directory and the journal; or why there are none for this build, "" when nothing was kept.
    Expected<std::optional<std::string>> open(Storage& st);
    const Over& over() const noexcept { return over_; }
    // Into a circuit that has nothing yet: the texts, and the numbers that its rules are to have.
    Expected<bool> begin(Storage& st, circuit::Circuit& c);
    // The rules are there: the rows. `beside`: those tables, to be filled. Or why it is not a state of these rules.
    Expected<std::optional<std::string>> rows(Storage& st, circuit::Circuit& c, std::span<const std::pair<circuit::Name, flow::Arrangement*>> beside);

    // ---- Writing, in the transaction that is about to be committed

    using Marks = std::map<uint64_t, Hash128>;
    // What the steps of the history added, if the journal can take it, and the marks that are others now. `over`: the rules are others
    // than what the store has, or something came not by steps.
    Expected<void> write(Storage& st, circuit::Circuit& c, std::span<const Beside> beside, std::span<const Added> added, Marks marks,
                         std::optional<Over> over);
    // How the transaction ended.
    void done(bool committed) noexcept;
    // What the store has is not of this circuit: the next time all is written.
    void forget() noexcept;
    // Bytes of what the last commit left in the store.
    uint64_t stored() const noexcept { return has_ ? has_->bytes : 0; }
    uint64_t journal() const noexcept { return has_ ? has_->journal_bytes : 0; }
    // Nothing is kept any more.
    Expected<void> clear(Storage& st);

private:
    struct Run {
        uint64_t number, rows, bytes;
    };
    struct Table {
        circuit::Name name;
        size_t columns{};
        std::vector<Run> runs{};
    };
    struct Has {                                 // what the store has
        std::vector<Table> tables{};
        uint64_t bytes{};                        // of runs
        uint64_t journal_end{}, journal_bytes{};
    };

    Expected<void> checkpoint(Storage& st, circuit::Circuit& c, std::span<const Beside> beside);

    std::optional<Has> has_, next_;              // committed; by the transaction that ends
    bool next_checkpoint_{};
    Over over_;
    std::optional<Over> next_over_;              // else `over_` with
    Marks next_marks_;
    std::unordered_map<uint64_t, uint32_t> places_, next_places_;              // the circuit's tables by their places in it: in `tables`
    std::unordered_map<std::string, uint32_t> beside_, next_beside_;           // the others, by their names
    // Of symbols and of records: the texts that came or went since the last commit, and the values to write anew at a checkpoint.
    std::vector<flow::Word> texts_[2];
    std::set<uint64_t> pieces_[2];
    std::vector<uint8_t> journal_;               // read, not yet used
    circuit::Numbers numbers_;
};

}
