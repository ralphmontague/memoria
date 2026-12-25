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

// The batch on the dataflow's edges and in its memories (docs/flow-design.md, 1-2): cells of
// one 64-bit word that compare as unsigned numbers, columns apart, in one Writ image that
// means the same at any address. A device reads it through the header alone.

#pragma once

#include <memoria/core/error.hpp>

#include <logos/writ/document.hpp>

#include <bit>
#include <cstdint>
#include <span>

namespace memoria::flow {

namespace lw = logos::writ;

using Word = uint64_t;

inline constexpr Word SIGN = Word{1} << 63;

constexpr Word word_of_int(int64_t v) noexcept { return Word(v) ^ SIGN; }
constexpr int64_t int_of_word(Word w) noexcept { return int64_t(w ^ SIGN); }

// -0 is 0; every NaN is one word, after +infinity: a total order and equality.
constexpr Word word_of_real(double v) noexcept
{
    const Word b = std::bit_cast<Word>(v + 0.0);
    const Word w = b ^ (Word(int64_t(b) >> 63) | SIGN);
    return v != v ? ~Word{0} : w;
}
constexpr double real_of_word(Word w) noexcept
{
    return std::bit_cast<double>(w ^ (Word(int64_t(~w) >> 63) | SIGN));
}

// The header's words (docs/flow-design.md, 2).
inline constexpr Word BATCH_MAGIC = 0x0100'776f'6c46'6d65;   // "emFlow", version 1
inline constexpr size_t HEADER_AT = 40;                      // its offset in every image
enum HeaderWord: size_t { H_MAGIC, H_ROWS, H_CAPACITY, H_COLUMNS, H_WEIGHTS, H_COLUMN };

// A batch's bytes, read in place: any process's, any device's.
class BatchView {
public:
    BatchView() = default;

    // CORRUPT_DATA when the header does not describe a batch within `image`.
    static Expected<BatchView> open(std::span<const uint8_t> image);

    size_t rows() const noexcept { return head_[H_ROWS]; }
    size_t columns() const noexcept { return head_[H_COLUMNS]; }
    const Word* column(size_t c) const noexcept { return reinterpret_cast<const Word*>(base() + head_[H_COLUMN + c]); }
    const int64_t* weights() const noexcept { return reinterpret_cast<const int64_t*>(base() + head_[H_WEIGHTS]); }

private:
    friend class Frame;
    explicit BatchView(const Word* head) noexcept: head_(head) {}
    const uint8_t* base() const noexcept { return reinterpret_cast<const uint8_t*>(head_) - HEADER_AT; }

    const Word* head_{};
};

// A batch being filled, in place: the receiver's bytes, laid out by `Batch::make`.
class Frame {
public:
    Frame() = default;

    // As BatchView::open.
    static Expected<Frame> open(std::span<uint8_t> image);

    size_t rows() const noexcept { return head_[H_ROWS]; }
    size_t capacity() const noexcept { return head_[H_CAPACITY]; }
    size_t columns() const noexcept { return head_[H_COLUMNS]; }
    Word* column(size_t c) const noexcept { return reinterpret_cast<Word*>(base() + head_[H_COLUMN + c]); }
    int64_t* weights() const noexcept { return reinterpret_cast<int64_t*>(base() + head_[H_WEIGHTS]); }
    void set_rows(size_t n) const noexcept { head_[H_ROWS] = n; }
    BatchView view() const noexcept { return BatchView(head_); }

private:
    friend class Batch;
    explicit Frame(Word* head) noexcept: head_(head) {}
    uint8_t* base() const noexcept { return reinterpret_cast<uint8_t*>(head_) - HEADER_AT; }

    Word* head_{};
};

// A batch owned: a frame to fill again and again, or a sealed one.
class Batch {
public:
    enum class Fill: uint8_t { zeroed, raw };

    Batch() = default;

    // No rows, room for `capacity`. `raw` leaves the cells unwritten: for the maker that
    // writes them all, as the image goes out whole.
    static Expected<Batch> make(size_t columns, size_t capacity, Fill fill = Fill::zeroed);

    explicit operator bool() const noexcept { return bool(doc_); }
    size_t rows() const noexcept { return view().rows(); }
    size_t columns() const noexcept { return view().columns(); }

    // Both valid while this batch is, and wherever it is moved to.
    Frame frame() noexcept { return Frame(head()); }
    BatchView view() const noexcept { return Frame(head()).view(); }
    std::span<const uint8_t> image() const noexcept { return {doc_.blob_data(), doc_.blob_size()}; }

private:
    Word* head() const noexcept { return reinterpret_cast<Word*>(const_cast<uint8_t*>(doc_.blob_data()) + HEADER_AT); }

    lw::WritCtr doc_;
};

}
