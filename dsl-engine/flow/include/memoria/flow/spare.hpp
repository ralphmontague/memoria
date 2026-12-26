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
// What a thread keeps to use again (docs/flow-design.md, 6): empty frames by their size, and the
// room that operators work in. Whoever runs on the thread takes them and gives them back, so that
// what is not running holds none. What was taken by one thread may be given back by another: it is
// memory of its own, and a thread that ends takes nothing with it but what lies in its store.

#pragma once

#include <memoria/flow/batch.hpp>

#include <bit>
#include <cstddef>
#include <memory>
#include <vector>

namespace memoria::flow {

// Frames are of so many rows at most and at least, and of the powers of two between.
inline constexpr size_t FRAME_ROWS = 1024;
inline constexpr size_t FRAME_LEAST = 8;

// The frame's size for so many rows, FRAME_ROWS at most.
constexpr size_t frame_size(size_t rows) noexcept { return rows <= FRAME_LEAST ? FRAME_LEAST : std::bit_ceil(rows); }

namespace detail {

struct SortRoom;

// A thread's store; none before its first use, and after its end.
struct Spare {
    static constexpr size_t SIZES = size_t(std::countr_zero(FRAME_ROWS) - std::countr_zero(FRAME_LEAST)) + 1;
    // What is kept at most of frames.
    static constexpr size_t MOST = 4 << 20;

    // By columns, then by size.
    std::vector<std::vector<Batch>> frames;
    size_t bytes{};                 // of the frames
    size_t next{};                  // where one is dropped from
    struct Words {
        std::unique_ptr<Word[]> words;
        size_t size;
    };
    std::vector<Words> rooms;
    std::vector<std::unique_ptr<SortRoom>> sorts;

    static size_t place(size_t columns, size_t size) noexcept
    {
        return columns * SIZES + size_t(std::countr_zero(size) - std::countr_zero(FRAME_LEAST));
    }
    static size_t bytes_of(size_t columns, size_t size) noexcept { return 256 + columns * 80 + (columns + 1) * size * sizeof(Word); }

    ~Spare();
};
extern constinit thread_local Spare* spare;

void give_slowly(Batch b) noexcept;

}

// An empty frame with room for `rows`, up to FRAME_ROWS: of frame_size(rows).
inline Expected<Batch> take_frame(size_t columns, size_t rows = FRAME_ROWS)
{
    const size_t size = frame_size(rows);
    if (detail::Spare* const s = detail::spare) [[likely]] {
        if (const size_t at = detail::Spare::place(columns, size); at < s->frames.size() && !s->frames[at].empty()) [[likely]] {
            auto& f = s->frames[at];
            Batch b = std::move(f.back());
            f.pop_back();
            s->bytes -= detail::Spare::bytes_of(columns, size);
            b.frame().set_rows(0);
            return b;
        }
    }
    return Batch::make(columns, size);
}

// One that nobody reads any more; a batch of another size, or beyond what a thread keeps, is freed.
inline void give_frame(Batch b) noexcept
{
    if (!b) {
        return;
    }
    const size_t size = b.frame().capacity(), columns = b.columns();
    if (detail::Spare* const s = detail::spare; s && std::has_single_bit(size) && size >= FRAME_LEAST && size <= FRAME_ROWS) [[likely]] {
        const size_t at = detail::Spare::place(columns, size), more = detail::Spare::bytes_of(columns, size);
        if (at < s->frames.size() && s->bytes + more <= detail::Spare::MOST) [[likely]] {
            s->bytes += more;
            s->frames[at].push_back(std::move(b));
            return;
        }
    }
    detail::give_slowly(std::move(b));
}

// Words to work in, not set to anything, till `give` or the end.
class Room {
public:
    Room() = default;
    explicit Room(size_t words) { take(words); }
    Room(Room&&) = delete;
    ~Room() noexcept { give(); }

    // It has none yet.
    void take(size_t words);
    void give() noexcept;
    explicit operator bool() const noexcept { return bool(words_); }
    template <typename T = Word>
    T* as(size_t word = 0) const noexcept { return reinterpret_cast<T*>(words_.get() + word); }

private:
    std::unique_ptr<Word[]> words_;
    size_t size_{};
};

// What this thread keeps, in bytes, and all of it back to the allocator: for one that will idle.
size_t spare_bytes() noexcept;
void drop_spare() noexcept;

}
