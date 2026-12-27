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

// The records of a circuit: a number for each list of fields, as a symbol is one for a text.
// Equal lists have one number, so a record is a cell like the others, and 0 is nil.

#pragma once

#include <memoria/ee/values.hpp>
#include <memoria/flow/symbols.hpp>

#include <optional>
#include <span>
#include <vector>

namespace memoria::circuit {

using flow::Word;

class Records {
public:
    struct Field {
        ee::Kind kind;
        Word word;
    };

    static constexpr Word NIL = flow::word_of_int(0);

    // As Symbols': those of `base` with their numbers, and its own after them.
    static Records on(const Records& base) { return Records(flow::Symbols::on(base.table_)); }
    Records() = default;

    // The word of the record, an integer's (`number` is a record's kind in a relation).
    Word intern(std::span<const Field> fields);
    // Nothing for nil, for what is no record, and past the last field.
    std::optional<Field> field(Word record, size_t i) const noexcept;
    size_t size() const noexcept { return table_.size(); }
    size_t bytes() const noexcept { return table_.bytes(); }

    // As Symbols': the records among `words`, and what they hold, records and symbols, are kept
    // by the next sweep.
    void mark(std::span<const Word> words, flow::Symbols& symbols);
    size_t sweep();
    bool sweep_due() const noexcept { return table_.sweep_due(); }

    // What they are in, for who keeps a copy: a record's bytes by its number less one.
    flow::Symbols& table() noexcept { return table_; }
    const flow::Symbols& table() const noexcept { return table_; }

private:
    explicit Records(flow::Symbols table): table_(std::move(table)) {}

    flow::Symbols table_;             // of the fields' bytes
    std::vector<uint8_t> marked_;     // by number, less those of the base

    std::string_view fields(Word record) const noexcept;
};

}
