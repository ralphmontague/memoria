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

#include <memoria/flow/symbols.hpp>

#include <algorithm>
#include <bit>
#include <functional>

namespace memoria::flow {

namespace {
constexpr size_t INSIDE = 15;      // a string's characters that it keeps in itself
}

Symbols Symbols::on(const Symbols& base)
{
    Symbols s;
    if (base.numbers()) {
        s.base_ = &base;
        s.below_ = base.numbers();
    }
    return s;
}

// Where the text is, or the free slot it would take.
size_t Symbols::place(std::string_view text, uint64_t hash) const noexcept
{
    const size_t mask = slots_.size() - 1;
    for (size_t i = hash & mask;; i = (i + 1) & mask) {
        const Slot& s = slots_[i];
        if (s.number == NONE || (s.hash == uint32_t(hash >> 32) && texts_[s.number - below_].text == text)) {
            return i;
        }
    }
}

void Symbols::rebuild(size_t slots)
{
    slots_.assign(slots, Slot{});
    const size_t mask = slots - 1;
    for (size_t n = 0; n < texts_.size(); n++) {
        if (texts_[n].used) {
            size_t i = texts_[n].hash & mask;
            while (slots_[i].number != NONE) {
                i = (i + 1) & mask;
            }
            slots_[i] = Slot{uint32_t(below_ + n), uint32_t(texts_[n].hash >> 32)};
        }
    }
}

std::optional<Word> Symbols::find(std::string_view text) const noexcept
{
    if (base_) {
        if (const auto n = base_->find(text)) {
            return n;
        }
    }
    if (slots_.empty()) {
        return std::nullopt;
    }
    const Slot& s = slots_[place(text, std::hash<std::string_view>{}(text))];
    return s.number == NONE ? std::nullopt : std::optional<Word>(s.number);
}

Word Symbols::intern(std::string_view text)
{
    if (base_) {
        if (const auto n = base_->find(text)) {
            return *n;
        }
    }
    if (2 * (size_ + 1) > slots_.size()) {
        rebuild(slots_.empty() ? 64 : slots_.size() * 2);
    }
    const uint64_t hash = std::hash<std::string_view>{}(text);
    Slot& s = slots_[place(text, hash)];
    if (s.number != NONE) {
        return s.number;
    }
    uint32_t n;
    if (free_.empty()) {
        n = uint32_t(numbers());
        texts_.push_back(Entry{std::string(text), hash, true});
    }
    else {
        n = free_.back();
        free_.pop_back();
        texts_[n - below_] = Entry{std::string(text), hash, true};
    }
    s = Slot{n, uint32_t(hash >> 32)};
    if (watching_) {
        touched_.push_back(n);
    }
    size_++;
    text_bytes_ += text.size() > INSIDE ? text.size() : 0;
    return n;
}

std::vector<Word> Symbols::touched()
{
    std::vector<Word> r = std::exchange(touched_, {});
    std::ranges::sort(r);
    r.erase(std::ranges::unique(r).begin(), r.end());
    return r;
}

void Symbols::restore(std::span<const std::pair<Word, std::string_view>> texts)
{
    texts_.clear();
    free_.clear();
    touched_.clear();
    size_ = swept_size_ = text_bytes_ = 0;
    for (const auto& [n, text]: texts) {
        while (numbers() <= n) {
            texts_.push_back(Entry{{}, 0, false});
        }
        texts_[size_t(n - below_)] = Entry{std::string(text), std::hash<std::string_view>{}(text), true};
        text_bytes_ += text.size() > INSIDE ? text.size() : 0;
        size_++;
    }
    for (size_t n = texts_.size(); n-- > 0;) {
        if (!texts_[n].used) {
            free_.push_back(uint32_t(below_ + n));
        }
    }
    rebuild(std::bit_ceil(std::max<size_t>(64, 2 * size_ + 2)));
    swept_size_ = size_;
}

void Symbols::mark(std::span<const Word> symbols)
{
    marks_.resize((texts_.size() + 63) / 64);
    for (const Word w: symbols) {
        if (const Word n = w - below_; w >= below_ && n < texts_.size()) {
            marks_[n / 64] |= uint64_t{1} << n % 64;
        }
    }
}

size_t Symbols::sweep()
{
    marks_.resize((texts_.size() + 63) / 64);
    const size_t before = size_;
    for (size_t n = 0; n < texts_.size(); n++) {
        if (texts_[n].used && !(marks_[n / 64] >> n % 64 & 1)) {
            text_bytes_ -= texts_[n].text.size() > INSIDE ? texts_[n].text.size() : 0;
            texts_[n] = Entry{{}, 0, false};
            free_.push_back(uint32_t(below_ + n));
            if (watching_) {
                touched_.push_back(below_ + n);
            }
            size_--;
        }
    }
    marks_.clear();
    if (size_ != before) {
        rebuild(slots_.size());
    }
    swept_size_ = size_;
    return before - size_;
}

}
