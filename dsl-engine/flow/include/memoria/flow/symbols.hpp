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

// The symbols of an engine: a number for each text (docs/flow-design.md, 1). Equal texts have
// one number, whose word is a cell. A number is free for another text once a sweep has found
// it in no batch.

#pragma once

#include <memoria/flow/batch.hpp>

#include <cstdint>
#include <deque>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace memoria::flow {

class Symbols {
public:
    // A table with the texts of another by their numbers, and its own after them. `base` outlives it, is not changed meanwhile, and stands
    // on none itself. Its texts are not swept here.
    static Symbols on(const Symbols& base);

    Word intern(std::string_view text);
    std::optional<Word> find(std::string_view text) const noexcept;
    // Valid until the symbol is swept.
    std::string_view text(Word symbol) const noexcept { return (symbol < below_ ? base_->texts_[size_t(symbol)] : texts_[size_t(symbol - below_)]).text; }
    // The numbers in use, without the base's.
    size_t size() const noexcept { return size_; }
    // What it takes itself, about: the texts and what finds them.
    size_t bytes() const noexcept { return text_bytes_ + texts_.size() * sizeof(Entry) + slots_.size() * sizeof(Slot); }
    // Of its own texts, but the short ones: less a sweep it only grows.
    size_t text_bytes() const noexcept { return text_bytes_; }
    // All numbers given are below it.
    size_t numbers() const noexcept { return below_ + texts_.size(); }
    // Those below it are the base's.
    size_t below() const noexcept { return below_; }

    // A sweep, between steps: `mark` every column of symbols there is, and what else holds
    // one (a word that is no number is passed over); then `sweep` frees the numbers not
    // marked. How many it freed.
    void mark(std::span<const Word> symbols);
    size_t sweep();
    // From now on: the numbers that got a text or lost it, each once, since the last call of
    // `touched`, for who keeps a copy.
    void watch() { watching_ = true; }
    std::vector<Word> touched();
    bool used(Word symbol) const noexcept
    {
        return symbol < below_ ? base_->used(symbol) : symbol - below_ < texts_.size() && texts_[size_t(symbol - below_)].used;
    }
    // A copy put back, in place of all there is but the base's: the texts by their numbers, no two alike.
    void restore(std::span<const std::pair<Word, std::string_view>> texts);

    // Whether as many were added since the last sweep as it had left: a sweep then costs a
    // constant for each symbol added.
    bool sweep_due() const noexcept { return size_ > 2 * swept_size_ + 1024; }

private:
    static constexpr uint32_t NONE = ~uint32_t{0};
    struct Entry {
        std::string text;
        uint64_t hash;
        bool used;
    };
    struct Slot {
        uint32_t number{NONE};
        uint32_t hash{};           // its high bits: most texts that differ are not compared
    };

    size_t place(std::string_view text, uint64_t hash) const noexcept;
    void rebuild(size_t slots);

    const Symbols* base_{};
    size_t below_{};               // the base's numbers
    std::deque<Entry> texts_;      // by their numbers, less those
    std::vector<uint32_t> free_;
    std::vector<Slot> slots_;      // open addressing, a power of two, at most half full
    std::vector<uint64_t> marks_;
    size_t size_{};
    size_t swept_size_{};
    bool watching_{};
    std::vector<Word> touched_;
    size_t text_bytes_{};          // of texts that are not in their strings themselves
};

}
