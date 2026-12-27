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

#include <memoria/circuit/saved.hpp>

#include <algorithm>

namespace memoria::circuit {

using flow::Arrangement;
using flow::Batch;
using flow::BatchView;
using flow::Word;

namespace {

constexpr size_t PIECE_ROWS = 1024;
constexpr size_t SEAL = sizeof(uint32_t);

uint32_t seal_of(int64_t number, std::span<const uint8_t> value) noexcept
{
    const auto h = block_hash(value).lo ^ uint64_t(number) * 0x9e3779b97f4a7c15u;
    return uint32_t(h ^ h >> 32);
}

std::unexpected<Error> damaged(int64_t number)
{
    return make_error(ErrorCode::CORRUPT_DATA, "value {} of kind {} is damaged", uint64_t(number) & ((uint64_t(1) << 56) - 1), uint64_t(number) >> 56);
}

constexpr int64_t rows_at(uint64_t kind, uint64_t run, uint64_t piece = 0) noexcept { return shelf_at(kind, run << 20 | piece); }

}

Expected<void> SealedShelf::each(int64_t from, int64_t to, const std::function<Expected<bool>(int64_t, std::span<const uint8_t>)>& fn)
{
    return to_.each(from, to, [&](int64_t number, std::span<const uint8_t> v) -> Expected<bool> {
        uint32_t seal;
        if (v.size() < SEAL) {
            return damaged(number);
        }
        const auto value = v.first(v.size() - SEAL);
        std::memcpy(&seal, value.data() + value.size(), SEAL);
        if (seal != seal_of(number, value)) {
            return damaged(number);
        }
        return fn(number, value);
    });
}

Expected<void> SealedShelf::put(int64_t number, std::span<const uint8_t> value)
{
    const uint32_t seal = seal_of(number, value);
    buf_.assign(value.begin(), value.end());
    buf_.resize(value.size() + SEAL);
    std::memcpy(buf_.data() + value.size(), &seal, SEAL);
    return to_.put(number, buf_);
}

Expected<void> put_bytes(Shelf& shelf, uint64_t kind, uint64_t from, std::span<const uint8_t> bytes)
{
    for (uint64_t n = from; !bytes.empty(); n++) {
        const auto part = bytes.first(std::min(SHELF_VALUE, bytes.size()));
        LOGOS_TRY_VOID(shelf.put(shelf_at(kind, n), part));
        bytes = bytes.subspan(part.size());
    }
    return {};
}

Expected<std::vector<uint8_t>> bytes_of(Shelf& shelf, uint64_t kind)
{
    std::vector<uint8_t> r;
    int64_t next = shelf_at(kind);
    LOGOS_TRY_VOID(shelf.each(shelf_at(kind), shelf_at(kind + 1), [&](int64_t number, std::span<const uint8_t> v) -> Expected<bool> {
        if (number != next++) {
            return damaged(next - 1);
        }
        r.insert(r.end(), v.begin(), v.end());
        return true;
    }));
    return r;
}

// ---- Rows

Expected<Batch> SortedRows::batch() const
{
    LOGOS_TRY(auto b, Batch::make(columns, std::max<size_t>(rows, 1), Batch::Fill::raw));
    const auto f = b.frame();
    for (size_t c = 0; c < columns; c++) {
        std::copy_n(cells.data() + c * rows, rows, f.column(c));
    }
    std::memcpy(f.weights(), weights(), rows * sizeof(Word));
    f.set_rows(rows);
    return b;
}

Expected<SortedRows> SortedRows::of(size_t columns, std::span<const Word> rows, std::span<const int64_t> weights,
                                    const std::function<Expected<void>()>& poll)
{
    constexpr size_t PART = 1 << 14;
    // A row's first word stands beside its number, so that most comparisons do not go to the row.
    struct Key {
        Word first;
        uint32_t row;
    };
    std::vector<Key> order(weights.size());
    for (size_t i = 0; i < order.size(); i++) {
        order[i] = {columns ? rows[i * columns] : 0, uint32_t(i)};
    }
    const auto row = [&](uint32_t i) { return rows.subspan(i * columns, columns); };
    const auto less = [&](const Key& a, const Key& b) {
        return a.first != b.first ? a.first < b.first : std::ranges::lexicographical_compare(row(a.row), row(b.row));
    };
    if (!std::ranges::is_sorted(order, less)) {
        // Parts, then what is of them together.
        const auto ask = [&] { return poll ? poll() : Expected<void>{}; };
        for (size_t i = 0; i < order.size(); i += PART) {
            std::ranges::sort(std::span(order).subspan(i, std::min(PART, order.size() - i)), less);
            LOGOS_TRY_VOID(ask());
        }
        std::vector<Key> to(order.size() > PART ? order.size() : 0);
        for (size_t size = PART; size < order.size(); size *= 2) {
            for (size_t i = 0; i < order.size(); i += 2 * size) {
                auto a = order.begin() + ptrdiff_t(i);
                const auto a_end = order.begin() + ptrdiff_t(std::min(i + size, order.size()));
                auto b = a_end;
                const auto b_end = order.begin() + ptrdiff_t(std::min(i + 2 * size, order.size()));
                for (auto out = to.begin() + ptrdiff_t(i); a != a_end || b != b_end;) {
                    const auto a_part = a + std::min<ptrdiff_t>(PART, a_end - a);
                    const auto b_part = a_part == a_end ? b_end : std::lower_bound(b, b_end, *a_part, less);
                    out = std::merge(a, a_part, b, b_part, out, less);
                    a = a_part;
                    b = b_part;
                    LOGOS_TRY_VOID(ask());
                }
            }
            order.swap(to);
        }
    }
    std::vector<std::pair<uint32_t, int64_t>> sums;
    sums.reserve(order.size());
    for (const auto& [_, i]: order) {
        if (!sums.empty() && std::ranges::equal(row(sums.back().first), row(i))) {
            sums.back().second += weights[i];
        }
        else {
            if (!sums.empty() && sums.back().second == 0) {
                sums.pop_back();
            }
            sums.emplace_back(i, weights[i]);
        }
    }
    if (!sums.empty() && sums.back().second == 0) {
        sums.pop_back();
    }
    SortedRows r{sums.size(), columns, std::vector<Word>(sums.size() * (columns + 1))};
    for (size_t c = 0; c < columns; c++) {
        for (size_t i = 0; i < sums.size(); i++) {
            r.cells[c * r.rows + i] = row(sums[i].first)[c];
        }
    }
    for (size_t i = 0; i < sums.size(); i++) {
        r.cells[columns * r.rows + i] = std::bit_cast<Word>(sums[i].second);
    }
    return r;
}

bool cancels_out(const Arrangement& a)
{
    std::vector<Word> rows;
    std::vector<int64_t> weights;
    for (const auto& run: a.runs()) {
        for (size_t i = 0; i < run.rows.rows(); i++) {
            for (size_t c = 0; c < a.columns(); c++) {
                rows.push_back(run.rows.column(c)[i]);
            }
            weights.push_back(run.rows.weights()[i]);
        }
    }
    return SortedRows::of(a.columns(), rows, weights)->rows == 0;
}

// ---- Tables

void SavedTables::write(PackWriter& w) const
{
    w.number(tables.size());
    for (const Table& t: tables) {
        w.name(t.name);
        w.number(t.columns);
        w.number(t.runs.size());
        for (const Run& r: t.runs) {
            w.number(r.number);
            w.number(r.rows);
            w.number(r.bytes);
        }
    }
}

void SavedTables::read(PackReader& r)
{
    bytes = 0;
    for (size_t n = r.count(); n > 0 && r.ok; n--) {
        Table& t = tables.emplace_back();
        t.name = r.name();
        t.columns = size_t(r.number());
        for (size_t k = r.count(); k > 0 && r.ok; k--) {
            const uint64_t number = r.number(), rows = r.number();
            t.runs.push_back({number, rows, r.number()});
            bytes += t.runs.back().bytes;
        }
    }
}

std::optional<std::unordered_map<std::string, uint32_t>> SavedTables::by_name() const
{
    std::unordered_map<std::string, uint32_t> named;
    for (uint32_t i = 0; i < tables.size(); i++) {
        named.emplace(key(tables[i].name), i);
    }
    return named.size() == tables.size() ? std::optional(std::move(named)) : std::nullopt;
}

Expected<std::optional<Arrangement>> SavedTables::rows(Shelf& shelf, uint64_t kind, size_t table, uint64_t& broken) const
{
    const Table& t = tables[table];
    std::vector<Arrangement::Sealed> runs;
    bool ok = true;
    for (const Run& run: t.runs) {
        LOGOS_TRY_VOID(shelf.poll());
        LOGOS_TRY(auto b, Batch::make(t.columns, run.rows, Batch::Fill::raw));
        const auto f = b.frame();
        size_t n = 0;
        LOGOS_TRY_VOID(shelf.each(rows_at(kind, run.number), rows_at(kind, run.number + 1), [&](int64_t, std::span<const uint8_t> v) -> Expected<bool> {
            PackReader r(v);
            const size_t k = size_t(r.number());
            ok = ok && r.ok && k <= run.rows - n;
            for (size_t c = 0; ok && c < t.columns; c++) {
                r.words(k, [to = f.column(c) + n](size_t i, Word w) { to[i] = w; });
            }
            if (ok) {
                r.words(k, [to = f.weights() + n](size_t i, Word w) { to[i] = flow::int_of_word(w); });
            }
            ok = ok && r.ok;
            n += k;
            return ok;
        }));
        if (!ok || n != run.rows) {
            broken = run.number;
            return std::nullopt;
        }
        f.set_rows(n);
        runs.push_back({run.number, std::move(b)});
    }
    LOGOS_TRY(auto a, Arrangement::of(t.columns, std::move(runs)));
    return std::optional(std::move(a));
}

TablesWriter::TablesWriter(Shelf& shelf, uint64_t kind, const SavedTables* had): shelf_(shelf), kind_(kind)
{
    if (had) {
        for (const auto& t: had->tables) {
            for (const auto& r: t.runs) {
                had_.emplace(r.number, r);
            }
        }
    }
}

Expected<uint32_t> TablesWriter::add(const Name& name, const Arrangement& a, const std::function<void(uint32_t, BatchView)>& young)
{
    const auto id = uint32_t(now_.tables.size());
    auto& t = now_.tables.emplace_back(name, a.columns());
    PackWriter w;
    for (const auto& run: a.own()) {
        const BatchView b = run.rows;
        if (run.number == 0) {
            young(id, b);
            continue;
        }
        if (const auto it = had_.find(run.number); it != had_.end()) {
            t.runs.push_back(it->second);
            had_.erase(it);
        }
        else {
            SavedTables::Run r{run.number, b.rows(), 0};
            for (size_t from = 0, piece = 0; from < b.rows(); from += PIECE_ROWS, piece++) {
                w.out.clear();
                w.rows(std::min(PIECE_ROWS, b.rows() - from), t.columns, [&](size_t k) { return b.column(k) + from; }, b.weights() + from);
                LOGOS_TRY_VOID(shelf_.put(rows_at(kind_, run.number, piece), w.out));
                r.bytes += w.out.size();
            }
            LOGOS_TRY_VOID(shelf_.poll());
            t.runs.push_back(r);
        }
        now_.bytes += t.runs.back().bytes;
    }
    return id;
}

Expected<SavedTables> TablesWriter::done()
{
    for (const auto& [number, run]: had_) {
        LOGOS_TRY_VOID(shelf_.drop(rows_at(kind_, number), rows_at(kind_, number + 1)));
    }
    had_.clear();
    return std::move(now_);
}

// ---- Texts

flow::Symbols& texts_of(Circuit& c, size_t table) noexcept { return table ? c.records().table() : c.symbols(); }

void put_text(PackWriter& w, const flow::Symbols& s, Word n)
{
    if (s.used(n)) {
        const auto t = s.text(n);
        w.number(t.size() + 1);
        w.out.insert(w.out.end(), t.begin(), t.end());
    }
    else {
        w.number(0);
    }
}

Expected<void> put_texts(Shelf& shelf, uint64_t kind, Circuit& c, size_t table, const std::set<uint64_t>* pieces)
{
    const auto& s = texts_of(c, table);
    PackWriter w;
    const auto piece = [&](uint64_t p) -> Expected<void> {
        w.out.clear();
        bool some = false;
        for (Word n = p * PIECE_TEXTS; n < (p + 1) * PIECE_TEXTS && n < s.numbers(); n++) {
            if (n < s.below()) {
                w.number(0);                        // another's to keep
                continue;
            }
            some = some || s.used(n);
            put_text(w, s, n);
        }
        const int64_t at = shelf_at(kind, text_piece(table, p));
        return some ? shelf.put(at, w.out) : shelf.drop(at, at + 1);
    };
    if (pieces) {
        for (const uint64_t p: *pieces) {
            LOGOS_TRY_VOID(piece(p));
        }
        return {};
    }
    for (uint64_t p = s.below() / PIECE_TEXTS; p * PIECE_TEXTS < s.numbers(); p++) {
        LOGOS_TRY_VOID(piece(p));
    }
    return {};
}

Expected<bool> read_texts(Shelf& shelf, uint64_t kind, size_t table, std::map<Word, std::string>& to)
{
    bool ok = true;
    const int64_t first = shelf_at(kind, text_piece(table, 0));
    LOGOS_TRY_VOID(shelf.each(first, shelf_at(kind, text_piece(table + 1, 0)), [&](int64_t at, std::span<const uint8_t> v) -> Expected<bool> {
        PackReader r(v);
        for (Word n = Word(at - first) * PIECE_TEXTS; r.more(); n++) {
            if (const uint64_t size = r.number()) {
                to.emplace_hint(to.end(), n, r.bytes(size - 1));
            }
        }
        ok = ok && r.ok;
        return ok;
    }));
    return ok;
}

}
