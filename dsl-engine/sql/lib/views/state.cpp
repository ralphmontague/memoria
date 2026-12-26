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
#include <format>

namespace memoria::sql::views {

using circuit::cancels_out;
using circuit::Circuit;
using circuit::Name;
using circuit::PackReader;
using circuit::PackWriter;
using circuit::PIECE_TEXTS;
using circuit::put_text;
using circuit::shelf_at;
using circuit::shelf_values;
using circuit::texts_of;
using flow::Arrangement;
using flow::BatchView;
using flow::Word;

namespace {

// What the values mean, and what the circuit's rows mean where their names do not say it: raised by hand. 2: the values have seals.
constexpr uint64_t FORMAT = 2;

// The values' numbers: a kind, then a number of it.
enum Kind: uint64_t { DIRECTORY, NUMBERS, TEXTS, ROWS, JOURNAL, END };
constexpr size_t JOURNAL_LEAST = 1 << 20;

// The journal's records.
enum Record: uint8_t { R_ROWS = 1, R_TEXTS, R_MARKS };

// The store's container as a shelf.
class ViewShelf final: public circuit::Shelf {
public:
    explicit ViewShelf(Storage& st): st_(st) {}

    Expected<void> each(int64_t from, int64_t to, const std::function<Expected<bool>(int64_t, std::span<const uint8_t>)>& fn) override
    {
        return st_.view_state(from, to, fn);
    }
    Expected<void> put(int64_t number, std::span<const uint8_t> value) override { return st_.put_view_state(number, value); }
    Expected<void> drop(int64_t from, int64_t to) override { return st_.drop_view_state(from, to); }
    Expected<void> poll() override { return st_.poll(); }

private:
    Storage& st_;
};

// What is damaged is as if it were not there: the rows can be made anew.
template <typename T>
Expected<T> unless_damaged(Expected<T> read, T else_)
{
    if (!read && error_code(read.error()) == ErrorCode::CORRUPT_DATA) {
        return else_;
    }
    return read;
}

// What else the rows depend on.
std::string made_by() { return std::format("{} {}", FORMAT, icu_version()); }

std::string key_of(const Name& n) { return circuit::SavedTables::key(n); }

}

// ---- Reading

Expected<std::optional<std::string>> StoredState::open(Storage& st)
{
    forget();
    auto why = unless_damaged(read_directory(st), std::optional<std::string>("it is damaged"));
    if (why && *why) {
        forget();
    }
    return why;
}
Expected<bool> StoredState::begin(Storage& st, Circuit& c) { return unless_damaged(read_texts(st, c), false); }
Expected<std::optional<std::string>> StoredState::rows(Storage& st, Circuit& c, std::span<const std::pair<Name, Arrangement*>> beside)
{
    return unless_damaged(read_rows(st, c, beside), std::optional<std::string>("its rows are damaged"));
}

Expected<std::optional<std::string>> StoredState::read_directory(Storage& st)
{
    ViewShelf view_shelf(st);
    circuit::SealedShelf shelf(view_shelf);
    LOGOS_TRY(const auto directory, circuit::bytes_of(shelf, DIRECTORY));
    PackReader r(directory);
    if (directory.empty()) {
        return std::string();
    }
    if (r.text() != made_by()) {
        return "another version of the program made it";
    }
    Has has;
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
    has.tables.read(r);
    const uint64_t young = r.number();           // of the journal's bytes: the rows that were in no run
    used_[0] = r.number();
    used_[1] = r.number();
    LOGOS_TRY(const auto numbers, circuit::bytes_of(shelf, NUMBERS));
    PackReader m(numbers);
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
    LOGOS_TRY(journal_, circuit::bytes_of(shelf, JOURNAL));
    has.journal_end = 0;
    LOGOS_TRY_VOID(shelf.each(shelf_at(JOURNAL), shelf_at(END), [&](int64_t n, std::span<const uint8_t>) -> Expected<bool> {
        has.journal_end = uint64_t(n - shelf_at(JOURNAL)) + 1;
        return true;
    }));
    // The marks there are now, and which texts' values the journal is past.
    PackReader j(journal_);
    while (j.more()) {
        switch (j.byte()) {
            case R_ROWS: {
                const uint64_t t = j.number();
                const size_t n = size_t(j.number());
                if (t >= has.tables.tables.size()) {
                    j.ok = false;
                    break;
                }
                for (size_t c = 0; j.ok && c <= has.tables.tables[t].columns; c++) {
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
        return "it cannot be read";
    }
    has.journal_bytes = journal_.size() - young;
    has_ = std::move(has);
    return std::nullopt;
}

Expected<bool> StoredState::read_texts(Storage& st, Circuit& c)
{
    ViewShelf view_shelf(st);
    circuit::SealedShelf shelf(view_shelf);
    bool ok = true;
    for (size_t table = 0; table < 2; table++) {
        std::map<Word, std::string> texts;
        LOGOS_TRY(const bool read, circuit::read_texts(shelf, TEXTS, table, texts));
        ok = ok && read && texts.size() == used_[table];       // one of the values that has them may be missing
        PackReader j(journal_);
        while (j.more()) {
            const uint8_t kind = j.byte();
            if (kind == R_ROWS) {
                const uint64_t t = j.number();
                const size_t n = size_t(j.number());
                for (size_t k = 0; k <= has_->tables.tables[t].columns; k++) {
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

Expected<std::optional<std::string>> StoredState::read_rows(Storage& st, Circuit& c, std::span<const std::pair<Name, Arrangement*>> beside)
{
    if (!c.as_expected()) {
        return "the views' rules are others";
    }
    const auto& there = has_->tables.tables;
    const auto names = has_->tables.by_name();
    if (!names) {
        return "two of its tables have one name";
    }
    const auto& named = *names;
    // Each table has its place. One of rules that are gone has none, and its rows cancel out.
    enum class In: uint8_t { nothing, circuit, beside };
    struct To {
        In in{};
        uint64_t place{};                        // in the circuit; in `beside`
    };
    const auto state = c.state();
    std::vector<To> to(there.size());
    const auto find = [&](const Name& name, size_t columns, In in, uint64_t place) {
        const auto i = named.find(key_of(name));
        if (i == named.end()) {
            return true;                         // there was nothing in it
        }
        to[i->second] = {in, place};
        return there[i->second].columns == columns;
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
    ViewShelf view_shelf(st);
    circuit::SealedShelf shelf(view_shelf);
    for (size_t i = 0; i < to.size(); i++) {
        uint64_t broken = 0;
        LOGOS_TRY(auto a, has_->tables.rows(shelf, ROWS, i, broken));
        if (!a) {
            return std::format("run {} cannot be read", broken);
        }
        switch (to[i].in) {
            case In::circuit: tables.emplace_back(to[i].place, std::move(*a)); break;
            case In::beside: *beside[to[i].place].second = std::move(*a); break;
            case In::nothing: gone.emplace(i, std::move(*a));
        }
    }
    LOGOS_TRY_VOID(c.restore(std::move(tables), [&](const circuit::TakeRows& take) -> Expected<void> {
        PackReader j(journal_);
        SortedRows rows;
        while (j.more()) {
            const uint8_t kind = j.byte();
            if (kind == R_ROWS) {
                const auto t = size_t(j.number());
                rows.rows = size_t(j.number());
                rows.columns = there[t].columns;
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
    const size_t most = std::max<size_t>(JOURNAL_LEAST, size_t(has_->tables.bytes / 4));
    PackWriter w;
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
    ViewShelf view_shelf(st);
    circuit::SealedShelf shelf(view_shelf);
    LOGOS_TRY_VOID(put_bytes(shelf, JOURNAL, has_->journal_end, w.out));
    next_ = has_;
    next_->journal_end += shelf_values(w.out.size());
    next_->journal_bytes += w.out.size();
    return {};
}

Expected<void> StoredState::checkpoint(Storage& st, Circuit& c, std::span<const Beside> beside)
{
    Has now;
    PackWriter w, young;
    ViewShelf view_shelf(st);
    circuit::SealedShelf shelf(view_shelf);
    if (has_) {
        LOGOS_TRY_VOID(shelf.drop(shelf_at(DIRECTORY), shelf_at(TEXTS)));
        LOGOS_TRY_VOID(shelf.drop(shelf_at(JOURNAL), shelf_at(END)));
    }
    else {
        LOGOS_TRY_VOID(st.drop_view_state());
    }
    circuit::TablesWriter tables(shelf, ROWS, has_ ? &has_->tables : nullptr);
    const auto table = [&](const Name& name, const Arrangement& a) {
        return tables.add(name, a, [&](uint32_t id, BatchView b) {
            young.byte(R_ROWS);
            young.number(id);
            young.rows(b.rows(), b.columns(), [&](size_t k) { return b.column(k); }, b.weights());
        });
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
    LOGOS_TRY(now.tables, tables.done());
    for (size_t t = 0; t < 2; t++) {
        LOGOS_TRY_VOID(circuit::put_texts(shelf, TEXTS, c, t, has_ ? &pieces_[t] : nullptr));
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
    LOGOS_TRY_VOID(put_bytes(shelf, NUMBERS, 0, w.out));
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
    now.tables.write(w);
    w.number(young.out.size());
    w.number(texts_of(c, 0).size());
    w.number(texts_of(c, 1).size());
    LOGOS_TRY_VOID(put_bytes(shelf, DIRECTORY, 0, w.out));
    LOGOS_TRY_VOID(put_bytes(shelf, JOURNAL, 0, young.out));
    now.journal_end = shelf_values(young.out.size());
    next_ = std::move(now);
    return {};
}

}
