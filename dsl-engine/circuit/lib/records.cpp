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

#include <memoria/circuit/records.hpp>

#include <cstring>
#include <string>

namespace memoria::circuit {

namespace {
constexpr size_t FIELD = 1 + sizeof(Word);      // its kind, its word
}

Word Records::intern(std::span<const Field> fields)
{
    std::string s(fields.size() * FIELD, '\0');
    for (size_t i = 0; i < fields.size(); i++) {
        s[i * FIELD] = char(fields[i].kind);
        std::memcpy(s.data() + i * FIELD + 1, &fields[i].word, sizeof(Word));
    }
    return flow::word_of_int(int64_t(table_.intern(s)) + 1);
}

std::string_view Records::fields(Word record) const noexcept
{
    const int64_t n = flow::int_of_word(record);
    return n > 0 && uint64_t(n) <= table_.numbers() ? table_.text(Word(n - 1)) : std::string_view{};
}

std::optional<Records::Field> Records::field(Word record, size_t i) const noexcept
{
    const auto s = fields(record);
    if (i >= s.size() / FIELD) {
        return std::nullopt;
    }
    Field f{ee::Kind(s[i * FIELD]), 0};
    std::memcpy(&f.word, s.data() + i * FIELD + 1, sizeof(Word));
    return f;
}

void Records::mark(std::span<const Word> words, flow::Symbols& symbols)
{
    marked_.resize(table_.numbers() - table_.below());
    std::vector<Word> open;
    for (const Word w: words) {
        open.push_back(w);
        while (!open.empty()) {
            const Word r = open.back();
            open.pop_back();
            const int64_t n = flow::int_of_word(r) - int64_t(table_.below());       // the base's hold what is the bases'
            if (n <= 0 || uint64_t(n) > marked_.size() || marked_[size_t(n - 1)]) {
                continue;
            }
            marked_[size_t(n - 1)] = 1;
            for (size_t i = 0;; i++) {
                const auto f = field(r, i);
                if (!f) {
                    break;
                }
                if (f->kind == ee::Kind::symbol) {
                    symbols.mark({&f->word, 1});
                }
                else if (f->kind == ee::Kind::number) {
                    open.push_back(f->word);        // it may be a record
                }
            }
        }
    }
}

size_t Records::sweep()
{
    for (size_t i = 0; i < marked_.size(); i++) {
        if (const Word n = table_.below() + i; marked_[i]) {
            table_.mark({&n, 1});
        }
    }
    marked_.clear();
    return table_.sweep();
}

}
