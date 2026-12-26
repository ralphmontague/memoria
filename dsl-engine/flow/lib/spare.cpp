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
#include <memoria/flow/spare.hpp>

#include "spare_sorts.hpp"

#include <algorithm>
#include <utility>

namespace memoria::flow {

namespace detail {

constinit thread_local Spare* spare = nullptr;

}

using detail::Spare;

namespace {

constexpr size_t ROOM_BYTES = 1 << 20;      // a room that is kept, a sort's
constexpr size_t SORT_BYTES = 4 << 20;
constexpr size_t ROOMS = 2, SORTS = 1;

// Whether the thread's store is gone: something of the process's end gives its frames after that.
constinit thread_local bool gone = false;

Spare* mine() noexcept
{
    if (!detail::spare && !gone) [[unlikely]] {
        static thread_local Spare s;
        detail::spare = &s;
    }
    return detail::spare;
}

// Frees frames in turn, whatever their size: those that nobody asks for go in the end.
void make_place(Spare& s, size_t more) noexcept
{
    for (size_t none = 0; s.bytes + more > Spare::MOST && none < s.frames.size(); s.next = (s.next + 1) % s.frames.size()) {
        auto& f = s.frames[s.next];
        if (f.empty()) {
            none++;
            continue;
        }
        none = 0;
        s.bytes -= Spare::bytes_of(f.back().columns(), f.back().frame().capacity());
        f.pop_back();
    }
}

}

detail::Spare::~Spare()
{
    gone = true;
    spare = nullptr;
}

void detail::give_slowly(Batch b) noexcept
{
    const size_t size = b.frame().capacity(), columns = b.columns();
    Spare* const s = mine();
    if (!s || size < FRAME_LEAST || size > FRAME_ROWS || !std::has_single_bit(size)) {
        return;
    }
    if (const size_t end = (columns + 1) * Spare::SIZES; s->frames.size() < end) {
        s->frames.resize(end);
    }
    const size_t more = Spare::bytes_of(columns, size);
    make_place(*s, more);
    if (s->bytes + more <= Spare::MOST) {
        s->frames[Spare::place(columns, size)].push_back(std::move(b));
        s->bytes += more;
    }
}

void Room::take(size_t words)
{
    if (Spare* const s = mine()) {
        for (size_t i = s->rooms.size(); i-- > 0;) {
            if (auto& r = s->rooms[i]; r.size >= words) {
                words_ = std::move(r.words);
                size_ = r.size;
                r = std::move(s->rooms.back());
                s->rooms.pop_back();
                return;
            }
        }
    }
    size_ = std::bit_ceil(std::max<size_t>(words, 2 * FRAME_ROWS));
    words_ = std::make_unique_for_overwrite<Word[]>(size_);
}

void Room::give() noexcept
{
    if (!words_) {
        return;
    }
    Spare* const s = mine();
    if (s && size_ * sizeof(Word) <= ROOM_BYTES) {
        // The largest are kept.
        if (s->rooms.size() < ROOMS) {
            s->rooms.push_back({std::move(words_), size_});
        }
        else if (auto least = std::ranges::min_element(s->rooms, {}, &Spare::Words::size); least->size < size_) {
            *least = {std::move(words_), size_};
        }
    }
    words_.reset();
}

std::unique_ptr<detail::SortRoom> take_sort_room()
{
    if (Spare* const s = mine(); s && !s->sorts.empty()) {
        auto r = std::move(s->sorts.back());
        s->sorts.pop_back();
        return r;
    }
    return std::make_unique<detail::SortRoom>();
}

void give_sort_room(std::unique_ptr<detail::SortRoom> r) noexcept
{
    if (Spare* const s = mine(); r && s && s->sorts.size() < SORTS && r->bytes() <= SORT_BYTES) {
        s->sorts.push_back(std::move(r));
    }
}

size_t spare_bytes() noexcept
{
    const Spare* const s = mine();
    if (!s) {
        return 0;
    }
    size_t n = s->bytes;
    for (const auto& r: s->rooms) {
        n += r.size * sizeof(Word);
    }
    for (const auto& r: s->sorts) {
        n += r->bytes();
    }
    return n;
}

void drop_spare() noexcept
{
    if (Spare* const s = mine()) {
        const auto drop = [](auto& v) { std::remove_reference_t<decltype(v)>().swap(v); };
        drop(s->frames);
        s->bytes = s->next = 0;
        drop(s->rooms);
        drop(s->sorts);
    }
}

}
