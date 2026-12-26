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

#include "state.hpp"

#include <memoria/sql/collation.hpp>

#include <algorithm>
#include <bit>
#include <cstring>
#include <format>
#include <numeric>

namespace memoria::sql::views {

using circuit::Circuit;
using circuit::Name;
using flow::Arrangement;
using flow::Batch;
using flow::BatchView;
using flow::Word;

namespace {

// What the values mean, and what the circuit's rows mean where their names do not say it: raised by hand.
constexpr uint64_t FORMAT = 1;

// The values' numbers: a kind, then a number of it.
enum Kind: uint64_t { DIRECTORY, NUMBERS, TEXTS, ROWS, JOURNAL, END };
constexpr int64_t at(Kind k, uint64_t n = 0) noexcept { return int64_t(uint64_t(k) << 56 | n); }
constexpr int64_t text_at(size_t table, uint64_t piece) noexcept { return at(TEXTS, uint64_t(table) << 48 | piece); }
constexpr int64_t rows_at(uint64_t run, uint64_t piece = 0) noexcept { return at(ROWS, run << 20 | piece); }

constexpr size_t PIECE_ROWS = 1024, PIECE_TEXTS = 256;
constexpr size_t VALUE = 32 << 10;               // of what is one after another
constexpr size_t JOURNAL_LEAST = 1 << 20;

// The journal's records.
enum Record: uint8_t { R_ROWS = 1, R_TEXTS, R_MARKS };

class Writer {
public:
    std::vector<uint8_t> out;

    void byte(uint8_t b) { out.push_back(b); }
    void number(uint64_t v)
    {
        for (; v >= 0x80; v >>= 7) {
            out.push_back(uint8_t(v) | 0x80);
        }
        out.push_back(uint8_t(v));
    }
    void fixed(uint64_t v)
    {
        const size_t n = out.size();
        out.resize(n + sizeof(v));
        std::memcpy(out.data() + n, &v, sizeof(v));
    }
    void name(const Name& n)
    {
        fixed(n.lo);
        fixed(n.hi);
    }
    void text(std::string_view s)
    {
        number(s.size());
        out.insert(out.end(), s.begin(), s.end());
    }
    // Words by their difference from the least, in as few bits as they need. A word near those of small integers has its least as one.
    void words(size_t n, auto&& word)
    {
        Word least = ~Word{0}, most = 0;
        for (size_t i = 0; i < n; i++) {
            least = std::min<Word>(least, word(i));
            most = std::max<Word>(most, word(i));
        }
        size_t width = n ? size_t(std::bit_width(most - least)) : 0;
        width = width > 56 ? 64 : width;
        const int64_t as_int = flow::int_of_word(least);
        const bool is_int = std::abs(as_int / 2) < int64_t(1) << 47;
        byte(uint8_t(width | (is_int ? 0x80 : 0)));
        number(!n ? 0 : is_int ? uint64_t(as_int) << 1 ^ uint64_t(as_int >> 63) : least);
        if (width == 0) {
            return;
        }
        const size_t from = out.size();
        out.resize(from + (n * width + 7) / 8 + 8);
        uint8_t* const to = out.data() + from;
        for (size_t i = 0, bit = 0; i < n; i++, bit += width) {
            uint64_t v;
            std::memcpy(&v, to + bit / 8, 8);
            v |= (word(i) - least) << bit % 8;
            std::memcpy(to + bit / 8, &v, 8);
        }
        out.resize(out.size() - 8);
    }
    void rows(size_t n, size_t columns, auto&& column, const int64_t* weights)
    {
        number(n);
        for (size_t c = 0; c < columns; c++) {
            const Word* const from = column(c);
            words(n, [from](size_t i) { return from[i]; });
        }
        words(n, [weights](size_t i) { return flow::word_of_int(weights[i]); });
    }
};

// After a read past the end, or of what is not there, `ok` is false and what comes is zeros.
class Reader {
public:
    explicit Reader(std::span<const uint8_t> from): from_(from) {}

    bool ok{true};
    bool more() const noexcept { return ok && !from_.empty(); }

    uint8_t byte()
    {
        const auto b = take(1);
        return b.empty() ? 0 : b[0];
    }
    uint64_t number()
    {
        uint64_t v = 0;
        for (int shift = 0; shift < 64; shift += 7) {
            const uint8_t b = byte();
            v |= uint64_t(b & 0x7f) << shift;
            if (!(b & 0x80)) {
                return v;
            }
        }
        ok = false;
        return 0;
    }
    // How many there are of what takes a byte at least.
    size_t count()
    {
        const uint64_t n = number();
        ok = ok && n <= from_.size();
        return ok ? size_t(n) : 0;
    }
    uint64_t fixed()
    {
        uint64_t v = 0;
        if (const auto b = take(sizeof(v)); !b.empty()) {
            std::memcpy(&v, b.data(), sizeof(v));
        }
        return v;
    }
    Name name()
    {
        const uint64_t lo = fixed();
        return {lo, fixed()};
    }
    std::string_view text()
    {
        const auto b = take(count());
        return {reinterpret_cast<const char*>(b.data()), b.size()};
    }
    std::string_view bytes(uint64_t n)
    {
        ok = ok && n <= from_.size();
        const auto b = take(ok ? size_t(n) : 0);
        return {reinterpret_cast<const char*>(b.data()), b.size()};
    }
    void skip_words(size_t n)
    {
        const size_t width = byte() & 0x7f;
        number();
        ok = ok && (width == 0 || n <= from_.size() * 8 / width);
        take(ok ? (n * width + 7) / 8 : 0);
    }
    void words(size_t n, auto&& put)
    {
        const uint8_t head = byte();
        const size_t width = head & 0x7f;
        const uint64_t v = number();
        const Word least = head & 0x80 ? flow::word_of_int(int64_t(v >> 1 ^ (0 - (v & 1)))) : v;
        ok = ok && (width <= 56 || width == 64) && (width == 0 || n <= from_.size() * 8 / width);
        const auto bytes = take(ok ? (n * width + 7) / 8 : 0);
        if (!ok) {
            return;
        }
        if (width == 0) {
            for (size_t i = 0; i < n; i++) {
                put(i, least);
            }
            return;
        }
        const Word mask = ~Word{0} >> (64 - width);
        size_t i = 0;
        // Eight bytes at a time while there are.
        for (size_t bit = 0; i < n && bit / 8 + 8 <= bytes.size(); i++, bit += width) {
            uint64_t w;
            std::memcpy(&w, bytes.data() + bit / 8, 8);
            put(i, least + (w >> bit % 8 & mask));
        }
        for (; i < n; i++) {
            const size_t bit = i * width;
            uint64_t w = 0;
            std::memcpy(&w, bytes.data() + bit / 8, std::min<size_t>(8, bytes.size() - bit / 8));
            put(i, least + (w >> bit % 8 & mask));
        }
    }

private:
    std::span<const uint8_t> take(size_t n)
    {
        ok = ok && n <= from_.size();
        const auto r = from_.first(ok ? n : 0);
        from_ = from_.subspan(r.size());
        return r;
    }

    std::span<const uint8_t> from_;
};

// Bytes as values one after another.
Expected<void> put_all(Storage& st, Kind kind, uint64_t from, std::span<const uint8_t> bytes)
{
    for (uint64_t n = from; !bytes.empty(); n++) {
        const auto part = bytes.first(std::min(VALUE, bytes.size()));
        LOGOS_TRY_VOID(st.put_view_state(at(kind, n), part));
        bytes = bytes.subspan(part.size());
    }
    return {};
}
constexpr uint64_t values_of(size_t bytes) noexcept { return (bytes + VALUE - 1) / VALUE; }

Expected<std::vector<uint8_t>> all_of(Storage& st, Kind kind)
{
    std::vector<uint8_t> r;
    LOGOS_TRY_VOID(st.view_state(at(kind), at(Kind(kind + 1)), [&](int64_t, std::span<const uint8_t> v) -> Expected<bool> {
        r.insert(r.end(), v.begin(), v.end());
        return true;
    }));
    return r;
}

// What else the rows depend on.
std::string made_by() { return std::format("{} {}", FORMAT, icu_version()); }

std::string key_of(const Name& n) { return {reinterpret_cast<const char*>(&n), sizeof(n)}; }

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
    return SortedRows::of(a.columns(), rows, weights).rows == 0;
}

flow::Symbols& texts_of(Circuit& c, size_t table) { return table ? c.records().table() : c.symbols(); }

void put_text(Writer& w, const flow::Symbols& s, Word n)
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

}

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

SortedRows SortedRows::of(size_t columns, std::span<const Word> rows, std::span<const int64_t> weights)
{
    std::vector<uint32_t> order(weights.size());
    std::iota(order.begin(), order.end(), 0u);
    const auto row = [&](uint32_t i) { return rows.subspan(i * columns, columns); };
    const auto less = [&](uint32_t a, uint32_t b) { return std::ranges::lexicographical_compare(row(a), row(b)); };
    if (!std::ranges::is_sorted(order, less)) {
        std::ranges::sort(order, less);
    }
    std::vector<std::pair<uint32_t, int64_t>> sums;
    sums.reserve(order.size());
    for (const uint32_t i: order) {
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

// ---- Reading

Expected<std::optional<std::string>> StoredState::open(Storage& st)
{
    forget();
    LOGOS_TRY(const auto directory, all_of(st, DIRECTORY));
    Reader r(directory);
    if (directory.empty()) {
        return std::string();
    }
    if (r.text() != made_by()) {
        return "another version of the program made it";
    }
    Has has;
    has.bytes = 0;
    for (size_t n = r.count(); n > 0 && r.ok; n--) {
        auto& leaves = over_.leaves[std::string(r.text())];
        for (size_t k = r.count(); k > 0; k--) {
            leaves.push_back(r.number());
        }
    }
    for (size_t n = r.count(); n > 0 && r.ok; n--) {
        const uint64_t table = r.number();
        over_.marks[table] = r.name();
    }
    for (size_t n = r.count(); n > 0 && r.ok; n--) {
        Table& t = has.tables.emplace_back();
        t.name = r.name();
        t.columns = size_t(r.number());
        for (size_t k = r.count(); k > 0; k--) {
            const uint64_t number = r.number(), rows = r.number();
            t.runs.push_back({number, rows, r.number()});
            has.bytes += t.runs.back().bytes;
        }
    }
    const uint64_t young = r.number();           // of the journal's bytes: the rows that were in no run
    LOGOS_TRY(const auto numbers, all_of(st, NUMBERS));
    Reader m(numbers);
    numbers_.patterns_end = m.number();
    numbers_.edges_end = m.number();
    numbers_.widths = m.number();
    for (auto* const to: {&numbers_.patterns, &numbers_.edges}) {
        uint64_t last = 0;
        for (size_t n = m.count(); n > 0 && m.ok; n--) {
            last += m.number();
            to->emplace_back(m.name(), last);
        }
    }
    LOGOS_TRY(journal_, all_of(st, JOURNAL));
    has.journal_end = 0;
    LOGOS_TRY_VOID(st.view_state(at(JOURNAL), at(END), [&](int64_t n, std::span<const uint8_t>) -> Expected<bool> {
        has.journal_end = uint64_t(n - at(JOURNAL)) + 1;
        return true;
    }));
    // The marks there are now, and which texts' values the journal is past.
    Reader j(journal_);
    while (j.more()) {
        switch (j.byte()) {
            case R_ROWS: {
                const uint64_t t = j.number();
                const size_t n = size_t(j.number());
                if (t >= has.tables.size()) {
                    j.ok = false;
                    break;
                }
                for (size_t c = 0; j.ok && c <= has.tables[t].columns; c++) {
                    j.skip_words(n);
                }
                break;
            }
            case R_TEXTS: {
                const size_t table = j.byte() & 1;
                uint64_t last = 0;
                for (size_t n = j.count(); n > 0 && j.ok; n--) {
                    last += j.number();
                    pieces_[table].insert(last / PIECE_TEXTS);
                    if (const uint64_t size = j.number()) {
                        j.bytes(size - 1);
                    }
                }
                break;
            }
            case R_MARKS:
                for (size_t n = j.count(); n > 0 && j.ok; n--) {
                    const uint64_t table = j.number();
                    over_.marks[table] = j.name();
                }
                break;
            default: j.ok = false;
        }
    }
    if (!r.ok || !m.ok || !j.ok || young > journal_.size()) {
        forget();
        return "it cannot be read";
    }
    has.journal_bytes = journal_.size() - young;
    has_ = std::move(has);
    return std::nullopt;
}

Expected<bool> StoredState::begin(Storage& st, Circuit& c)
{
    bool ok = true;
    for (size_t table = 0; table < 2; table++) {
        std::map<Word, std::string> texts;
        LOGOS_TRY_VOID(st.view_state(text_at(table, 0), text_at(table + 1, 0), [&](int64_t at, std::span<const uint8_t> v) -> Expected<bool> {
            Reader r(v);
            Word n = Word(at - text_at(table, 0)) * PIECE_TEXTS;
            for (; r.more(); n++) {
                if (const uint64_t size = r.number()) {
                    texts.emplace_hint(texts.end(), n, r.bytes(size - 1));
                }
            }
            ok = ok && r.ok;
            return ok;
        }));
        Reader j(journal_);
        while (j.more()) {
            const uint8_t kind = j.byte();
            if (kind == R_ROWS) {
                const uint64_t t = j.number();
                const size_t n = size_t(j.number());
                for (size_t k = 0; k <= has_->tables[t].columns; k++) {
                    j.skip_words(n);
                }
            }
            else if (kind == R_TEXTS) {
                const bool mine = j.byte() == table;
                uint64_t last = 0;
                for (size_t n = j.count(); n > 0; n--) {
                    last += j.number();
                    const uint64_t size = j.number();
                    const auto text = j.bytes(size ? size - 1 : 0);
                    if (mine) {
                        size ? void(texts[last] = text) : void(texts.erase(last));
                    }
                }
            }
            else {
                for (size_t n = j.count(); n > 0; n--) {
                    j.number();
                    j.name();
                }
            }
        }
        std::vector<std::pair<Word, std::string_view>> all(texts.begin(), texts.end());
        texts_of(c, table).restore(all);
        texts_of(c, table).watch();
    }
    if (ok) {
        LOGOS_TRY_VOID(c.expect(std::exchange(numbers_, {})));
    }
    return ok;
}

Expected<std::optional<std::string>> StoredState::rows(Storage& st, Circuit& c, std::span<const std::pair<Name, Arrangement*>> beside)
{
    if (!c.as_expected()) {
        return "the views' rules are others";
    }
    std::unordered_map<std::string, uint32_t> named;
    for (uint32_t i = 0; i < has_->tables.size(); i++) {
        named.emplace(key_of(has_->tables[i].name), i);
    }
    if (named.size() != has_->tables.size()) {
        return "two of its tables have one name";
    }
    // Each table has its place. One of rules that are gone has none, and its rows cancel out.
    enum class In: uint8_t { nothing, circuit, beside };
    struct To {
        In in{};
        uint64_t place{};                        // in the circuit; in `beside`
    };
    const auto state = c.state();
    std::vector<To> to(has_->tables.size());
    const auto find = [&](const Name& name, size_t columns, In in, uint64_t place) {
        const auto i = named.find(key_of(name));
        if (i == named.end()) {
            return true;                         // there was nothing in it
        }
        to[i->second] = {in, place};
        return has_->tables[i->second].columns == columns;
    };
    for (const auto& t: state) {
        if (!find(t.name, t.rows->columns(), In::circuit, t.at)) {
            return "a table has other columns";
        }
        if (const auto i = named.find(key_of(t.name)); i != named.end()) {
            places_.emplace(t.at, i->second);
        }
    }
    for (size_t i = 0; i < beside.size(); i++) {
        if (!find(beside[i].first, beside[i].second->columns(), In::beside, i)) {
            return "a view has other columns";
        }
        if (const auto k = named.find(key_of(beside[i].first)); k != named.end()) {
            beside_.emplace(k->first, k->second);
        }
    }
    std::vector<std::pair<uint64_t, Arrangement>> tables;
    std::unordered_map<size_t, Arrangement> gone;
    bool ok = true;
    for (size_t i = 0; i < to.size(); i++) {
        const Table& t = has_->tables[i];
        std::vector<Arrangement::Sealed> runs;
        for (const Run& run: t.runs) {
            LOGOS_TRY_VOID(st.poll());
            LOGOS_TRY(auto b, Batch::make(t.columns, run.rows, Batch::Fill::raw));
            const auto f = b.frame();
            size_t n = 0;
            LOGOS_TRY_VOID(st.view_state(rows_at(run.number), rows_at(run.number + 1), [&](int64_t, std::span<const uint8_t> v) -> Expected<bool> {
                Reader r(v);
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
                return std::format("run {} cannot be read", run.number);
            }
            f.set_rows(n);
            runs.push_back({run.number, std::move(b)});
        }
        LOGOS_TRY(auto a, Arrangement::of(t.columns, std::move(runs)));
        switch (to[i].in) {
            case In::circuit: tables.emplace_back(to[i].place, std::move(a)); break;
            case In::beside: *beside[to[i].place].second = std::move(a); break;
            case In::nothing: gone.emplace(i, std::move(a));
        }
    }
    LOGOS_TRY_VOID(c.restore(std::move(tables), [&](const circuit::TakeRows& take) -> Expected<void> {
        Reader j(journal_);
        SortedRows rows;
        while (j.more()) {
            const uint8_t kind = j.byte();
            if (kind == R_ROWS) {
                const auto t = size_t(j.number());
                rows.rows = size_t(j.number());
                rows.columns = has_->tables[t].columns;
                rows.cells.resize(rows.rows * (rows.columns + 1));
                for (size_t k = 0; k < rows.columns; k++) {
                    j.words(rows.rows, [to = rows.cells.data() + k * rows.rows](size_t i, Word w) { to[i] = w; });
                }
                j.words(rows.rows, [to = rows.cells.data() + rows.columns * rows.rows](size_t i, Word w) { to[i] = std::bit_cast<Word>(flow::int_of_word(w)); });
                if (to[t].in == In::circuit) {
                    LOGOS_TRY_VOID(take(to[t].place, rows.rows, rows.columns, rows.cells.data(), rows.weights()));
                }
                else {
                    LOGOS_TRY(const auto b, rows.batch());
                    LOGOS_TRY_VOID((to[t].in == In::beside ? *beside[to[t].place].second : gone.at(t)).add(b.view()));
                }
            }
            else if (kind == R_TEXTS) {
                j.byte();
                for (size_t n = j.count(); n > 0; n--) {
                    j.number();
                    const uint64_t size = j.number();
                    j.bytes(size ? size - 1 : 0);
                }
            }
            else {
                for (size_t n = j.count(); n > 0; n--) {
                    j.number();
                    j.name();
                }
            }
        }
        return {};
    }));
    for (const auto& [t, a]: gone) {
        if (!cancels_out(a)) {
            return std::format("table {} of its {} is not known", t, to.size());
        }
    }
    journal_ = {};
    return std::nullopt;
}

// ---- Writing

void StoredState::forget() noexcept
{
    has_.reset();
    next_.reset();
    next_checkpoint_ = false;
    over_ = {};
    next_over_.reset();
    next_marks_.clear();
    places_.clear();
    next_places_.clear();
    beside_.clear();
    next_beside_.clear();
    for (size_t t = 0; t < 2; t++) {
        texts_[t].clear();
        pieces_[t].clear();
    }
    journal_ = {};
    numbers_ = {};
}

void StoredState::done(bool committed) noexcept
{
    if (committed && next_) {
        if (next_checkpoint_) {
            places_ = std::move(next_places_);
            beside_ = std::move(next_beside_);
            pieces_[0].clear();
            pieces_[1].clear();
        }
        has_ = std::move(next_);
        if (next_over_) {
            over_ = std::move(*next_over_);
        }
        for (const auto& [table, mark]: next_marks_) {
            over_.marks[table] = mark;
        }
        texts_[0].clear();
        texts_[1].clear();
    }
    next_.reset();
    next_over_.reset();
    next_marks_.clear();
    next_checkpoint_ = false;
    next_places_.clear();
    next_beside_.clear();
}

Expected<void> StoredState::clear(Storage& st)
{
    forget();
    return st.drop_view_state();
}

Expected<void> StoredState::write(Storage& st, Circuit& c, std::span<const Beside> beside, std::span<const Added> added, Marks marks,
                                  std::optional<Over> over)
{
    for (size_t t = 0; t < 2; t++) {
        for (const Word n: texts_of(c, t).touched()) {
            texts_[t].push_back(n);
            pieces_[t].insert(n / PIECE_TEXTS);
        }
    }
    next_over_ = std::move(over);
    next_marks_ = std::move(marks);
    if (next_over_ || !has_) {
        return checkpoint(st, c, beside);
    }
    const size_t most = std::max<size_t>(JOURNAL_LEAST, size_t(has_->bytes / 4));
    Writer w;
    bool fits = true;
    const auto room = [&] { return fits = fits && has_->journal_bytes + w.out.size() <= most; };
    LOGOS_TRY_VOID(c.added([&](uint64_t place, size_t n, size_t columns, const Word* cells, const Word* weights) -> Expected<void> {
        const auto t = places_.find(place);
        fits = fits && t != places_.end();
        if (!room() || n == 0) {
            return {};
        }
        w.byte(R_ROWS);
        w.number(t->second);
        w.rows(n, columns, [&](size_t k) { return cells + k * n; }, reinterpret_cast<const int64_t*>(weights));
        return {};
    }));
    for (const Added& a: added) {
        const auto t = beside_.find(key_of(a.name));
        fits = fits && t != beside_.end();
        if (!room() || a.rows.rows == 0) {
            continue;
        }
        w.byte(R_ROWS);
        w.number(t->second);
        w.rows(a.rows.rows, a.rows.columns, [&](size_t k) { return a.rows.cells.data() + k * a.rows.rows; }, reinterpret_cast<const int64_t*>(a.rows.weights()));
    }
    for (size_t t = 0; t < 2 && room(); t++) {
        std::ranges::sort(texts_[t]);
        texts_[t].erase(std::ranges::unique(texts_[t]).begin(), texts_[t].end());
        if (texts_[t].empty()) {
            continue;
        }
        w.byte(R_TEXTS);
        w.byte(uint8_t(t));
        w.number(texts_[t].size());
        for (Word last = 0; const Word n: texts_[t]) {
            w.number(n - last);
            put_text(w, texts_of(c, t), n);
            last = n;
        }
    }
    w.byte(R_MARKS);
    w.number(next_marks_.size());
    for (const auto& [table, mark]: next_marks_) {
        w.number(table);
        w.name(mark);
    }
    if (!room()) {
        return checkpoint(st, c, beside);
    }
    LOGOS_TRY_VOID(put_all(st, JOURNAL, has_->journal_end, w.out));
    next_ = has_;
    next_->journal_end += values_of(w.out.size());
    next_->journal_bytes += w.out.size();
    return {};
}

Expected<void> StoredState::checkpoint(Storage& st, Circuit& c, std::span<const Beside> beside)
{
    Has now;
    Writer w, young;
    // The runs there are.
    std::unordered_map<uint64_t, Run> had;
    if (has_) {
        for (const Table& t: has_->tables) {
            for (const Run& r: t.runs) {
                had.emplace(r.number, r);
            }
        }
        LOGOS_TRY_VOID(st.drop_view_state(at(DIRECTORY), at(TEXTS)));
        LOGOS_TRY_VOID(st.drop_view_state(at(JOURNAL), at(END)));
    }
    else {
        LOGOS_TRY_VOID(st.drop_view_state());
    }
    const auto table = [&](const Name& name, const Arrangement& a) -> Expected<uint32_t> {
        const auto id = uint32_t(now.tables.size());
        Table& t = now.tables.emplace_back(name, a.columns());
        for (const auto& run: a.runs()) {
            const BatchView b = run.rows;
            if (run.number == 0) {
                young.byte(R_ROWS);
                young.number(id);
                young.rows(b.rows(), t.columns, [&](size_t k) { return b.column(k); }, b.weights());
                continue;
            }
            if (const auto it = had.find(run.number); it != had.end()) {
                t.runs.push_back(it->second);
                had.erase(it);
            }
            else {
                Run r{run.number, b.rows(), 0};
                for (size_t from = 0, piece = 0; from < b.rows(); from += PIECE_ROWS, piece++) {
                    w.out.clear();
                    w.rows(std::min(PIECE_ROWS, b.rows() - from), t.columns, [&](size_t k) { return b.column(k) + from; }, b.weights() + from);
                    LOGOS_TRY_VOID(st.put_view_state(rows_at(run.number, piece), w.out));
                    r.bytes += w.out.size();
                }
                LOGOS_TRY_VOID(st.poll());
                t.runs.push_back(r);
            }
            now.bytes += t.runs.back().bytes;
        }
        return id;
    };
    next_checkpoint_ = true;
    next_places_.clear();
    next_beside_.clear();
    for (const auto& t: c.state()) {
        LOGOS_TRY(const uint32_t id, table(t.name, *t.rows));
        next_places_.emplace(t.at, id);
    }
    for (const Beside& b: beside) {
        LOGOS_TRY(const uint32_t id, table(b.name, *b.rows));
        next_beside_.emplace(key_of(b.name), id);
    }
    for (const auto& [number, run]: had) {
        LOGOS_TRY_VOID(st.drop_view_state(rows_at(number), rows_at(number + 1)));
    }
    // Texts.
    for (size_t t = 0; t < 2; t++) {
        const auto& s = texts_of(c, t);
        const auto piece = [&](uint64_t p) -> Expected<void> {
            w.out.clear();
            bool some = false;
            for (Word n = p * PIECE_TEXTS; n < (p + 1) * PIECE_TEXTS && n < s.numbers(); n++) {
                some = some || s.used(n);
                put_text(w, s, n);
            }
            return some ? st.put_view_state(text_at(t, p), w.out) : st.drop_view_state(text_at(t, p), text_at(t, p + 1));
        };
        if (has_) {
            for (const uint64_t p: pieces_[t]) {
                LOGOS_TRY_VOID(piece(p));
            }
            continue;
        }
        for (uint64_t p = 0; p * PIECE_TEXTS < s.numbers(); p++) {
            LOGOS_TRY_VOID(piece(p));
        }
    }
    // The numbers.
    w.out.clear();
    const circuit::Numbers numbers = c.numbers();
    w.number(numbers.patterns_end);
    w.number(numbers.edges_end);
    w.number(numbers.widths);
    for (const auto* const of: {&numbers.patterns, &numbers.edges}) {
        w.number(of->size());
        for (uint64_t last = 0; const auto& [name, number]: *of) {
            w.number(number - last);
            w.name(name);
            last = number;
        }
    }
    LOGOS_TRY_VOID(put_all(st, NUMBERS, 0, w.out));
    // The directory.
    w.out.clear();
    w.text(made_by());
    Over is = next_over_ ? *next_over_ : over_;
    for (const auto& [t, mark]: next_marks_) {
        is.marks[t] = mark;
    }
    w.number(is.leaves.size());
    for (const auto& [key, leaves]: is.leaves) {
        w.text(key);
        w.number(leaves.size());
        for (const uint64_t l: leaves) {
            w.number(l);
        }
    }
    w.number(is.marks.size());
    for (const auto& [oid, mark]: is.marks) {
        w.number(oid);
        w.name(mark);
    }
    w.number(now.tables.size());
    for (const Table& t: now.tables) {
        w.name(t.name);
        w.number(t.columns);
        w.number(t.runs.size());
        for (const Run& r: t.runs) {
            w.number(r.number);
            w.number(r.rows);
            w.number(r.bytes);
        }
    }
    w.number(young.out.size());
    LOGOS_TRY_VOID(put_all(st, DIRECTORY, 0, w.out));
    LOGOS_TRY_VOID(put_all(st, JOURNAL, 0, young.out));
    now.journal_end = values_of(young.out.size());
    next_ = std::move(now);
    return {};
}

}
