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

// The incremental views (docs/sql-datalog-views-design.md, 5 and 12): one circuit a branch, the
// programs of all its incremental views rules in it. A table's changes are given to it as they
// are written, a statement's end makes a step, and what the step did to the outputs is written to
// the views' tables. It is in memory, and what it takes to make it again is in the store (17;
// state.hpp): the first write to a table that a view reads takes it from there, or fills it.
// SQL's views are rules too (13; rules.hpp), their rows with cells that tell equal ones apart.

#include "keeper.hpp"
#include "row_ids.hpp"
#include "rules.hpp"
#include "state.hpp"

#include "../analyze/internal.hpp"
#include "../analyze/l3.hpp"

#include <memoria/circuit/circuit.hpp>
#include <memoria/ee/analysis.hpp>
#include <memoria/sql/datalog.hpp>
#include <memoria/sql/errors.hpp>

#include <cctype>
#include <charconv>
#include <format>
#include <map>
#include <optional>
#include <set>
#include <unordered_map>
#include <unordered_set>

namespace memoria::sql {

namespace {

using circuit::Circuit;
using circuit::Name;
using ee::Kind;
using flow::Word;
using logos::writ::WritCtr;
using Null = DatalogTable::Column::Null;
using views::Layout;
using views::RowsAt;
using views::Scalars;

// A program or an SQL query as the catalog has it.
struct Wanted {
    std::string name;                            // as messages show it
    bool kept{};                                 // an incremental view; else one computed that such a one reads
    std::shared_ptr<const WritCtr> def;
    std::shared_ptr<const l3::ProgramQuery> is;  // `plain`: a program; else what the query reads itself
    QueryH query{};                              // SQL's
    std::string stamp{};                         // SQL's: all that its rules are made of, but for the rows
};

// The columns of a table that some program reads, the same way: a relation of the circuit. SQL reads them with NULLs, and with the
// row's RID.
struct Base {
    struct Column {
        TypeId type;
        bool own;                                // one of SQL's types (datalog_domain): its values are made the program's
        Kind kind;
        Null null;
        std::string text;                        // `or`'s value: a symbol's text,
        Word word{};                             // or the word of another kind
    };
    // A table with its rows: the table itself, or a partition, whose columns may be in another order.
    struct Leaf {
        uint64_t table;
        std::vector<int> at;                     // where the columns are in its rows
    };
    uint64_t table{};
    std::vector<int32_t> attnums;
    std::vector<Column> columns;
    std::vector<Leaf> leaves;
    size_t relation{};
    size_t readers{};
    std::optional<Layout> sql;                   // SQL's: `columns` is empty
    std::optional<size_t> rid, oid;              // its cells for the RID, and the partition's
};

// A grouping of the circuit: what its rows are made from, and they.
struct Groups {
    std::vector<Kind> from, values;
    std::vector<uint8_t> extremes;
    size_t group{};
    size_t of{}, relation{};
    bool like(const Groups& g) const noexcept { return from == g.from && values == g.values && extremes == g.extremes && group == g.group; }
};

struct Loaded {
    Wanted is;
    size_t output{};                             // the circuit's
    Layout layout;                               // its rows'
    std::vector<ee::Rule> rules;
    std::vector<std::string> bases;              // keys
    std::vector<uint64_t> programs;              // that it reads
    std::vector<std::pair<std::vector<Kind>, size_t>> own;      // the circuit's relations that are its own
    std::vector<Groups> groups;                  // and those of groupings
    std::vector<std::pair<size_t, int64_t>> dues;               // of these the ones whose rows go by the time: their relations, and shifts (views::Due)
    std::string key;                             // what it is, the same after an open
    size_t made{};                               // relations of its own that have a key
    std::optional<RowPlaces> ids;                // of an incremental view: where its rows are
    bool fresh{true};                            // its table was not looked at yet

    size_t width() const noexcept { return layout.kinds.size(); }
    // Whether rows may be equal but for what tells them apart.
    bool is_bag() const noexcept { return layout.shown < layout.kinds.size(); }
};

Unexpected sql_error_hint(std::string_view state, std::string message, std::string_view hint)
{
    return sql_error_detail_hint(state, std::move(message), "", hint);
}

template <typename Fn>
void each_atom(std::vector<ee::Literal>& body, Fn&& fn);

template <typename Fn>
void each_atom(ee::Expr& e, Fn&& fn)
{
    for (auto& a: e.args) {
        each_atom(*a, fn);
    }
    each_atom(e.body, fn);
}

template <typename Fn>
void each_atom(std::vector<ee::Literal>& body, Fn&& fn)
{
    for (auto& l: body) {
        if (l.kind == ee::LitKind::constraint) {
            each_atom(*l.cond, fn);
            continue;
        }
        fn(l.atom);
        for (auto& a: l.atom.args) {
            each_atom(*a, fn);
        }
    }
}

// Every atom of the rule, its head's first.
template <typename Fn>
void each_atom(ee::Rule& r, Fn&& fn)
{
    fn(r.head);
    for (auto& a: r.head.args) {
        each_atom(*a, fn);
    }
    each_atom(r.body, fn);
}

const ee::Expr* calls(const ee::Expr& e, std::string_view name);
const ee::Expr* calls(const std::vector<ee::Literal>& body, std::string_view name)
{
    for (const auto& l: body) {
        if (const ee::Expr* f = l.cond ? calls(*l.cond, name) : nullptr) {
            return f;
        }
        for (const auto& a: l.atom.args) {
            if (const ee::Expr* f = calls(*a, name)) {
                return f;
            }
        }
    }
    return nullptr;
}
const ee::Expr* calls(const ee::Expr& e, std::string_view name)
{
    if (e.op == ee::ExprOp::functor && e.name == name) {
        return &e;
    }
    for (const auto& a: e.args) {
        if (const ee::Expr* f = calls(*a, name)) {
            return f;
        }
    }
    return calls(e.body, name);
}

// `to(x_c0, x_c1, ..) :- from(x0, x1, ..).`, analysed; the relations are 0 and 1.
Expected<ee::Rule> columns_of(std::span<const Kind> from, std::span<const size_t> columns)
{
    ee::Program p;
    p.file = "program";
    const auto relation = [&](const char* name, auto&& kinds, size_t n) {
        ee::RelDecl d;
        d.name = name;
        d.input = d.output = true;
        for (size_t i = 0; i < n; i++) {
            ee::Attr a;
            a.name = std::format("x{}", i);
            a.kind = kinds(i);
            d.attrs.push_back(std::move(a));
        }
        p.add_rel(std::move(d));
    };
    relation("from", [&](size_t i) { return from[i]; }, from.size());
    relation("to", [&](size_t i) { return from[columns[i]]; }, columns.size());
    const auto var = [](size_t i) {
        auto v = std::make_shared<ee::Expr>();
        v->op = ee::ExprOp::var;
        v->name = std::format("x{}", i);
        return v;
    };
    ee::Rule r;
    r.head.rel = "to";
    for (const size_t c: columns) {
        r.head.args.push_back(var(c));
    }
    ee::Literal l;
    l.kind = ee::LitKind::atom;
    l.atom.rel = "from";
    for (size_t i = 0; i < from.size(); i++) {
        if (std::ranges::contains(columns, i)) {
            l.atom.args.push_back(var(i));
        }
        else {
            auto any = std::make_shared<ee::Expr>();
            any->op = ee::ExprOp::unnamed;
            l.atom.args.push_back(std::move(any));
        }
    }
    r.body.push_back(std::move(l));
    p.rules.push_back(std::move(r));
    LOGOS_TRY(auto a, ee::analyse(std::move(p)));
    return std::move(a.program.rules[0]);
}

int64_t integer_of(std::string_view t)
{
    const bool minus = t.starts_with('-');
    t.remove_prefix(minus || t.starts_with('+') ? 1 : 0);
    int base = 10;
    if (t.starts_with("0x") || t.starts_with("0X")) {
        base = 16;
    }
    else if (t.starts_with("0b") || t.starts_with("0B")) {
        base = 2;
    }
    t.remove_prefix(base == 10 ? 0 : 2);
    uint64_t v = 0;
    std::from_chars(t.data(), t.data() + t.size(), v, base);
    return minus ? int64_t(0 - v) : int64_t(v);
}

// The word of a number that a .table has in place of a NULL.
Word literal_word(Kind kind, const ee::Expr& e)
{
    return kind == Kind::float_ ? flow::word_of_real(e.literal_float ? std::strtod(e.text.c_str(), nullptr) : double(integer_of(e.text)))
                                : flow::word_of_int(integer_of(e.text));
}

class Keeper final: public ViewKeeper {
public:
    Expected<void> before(Storage& st, const Table& t) override
    {
        if (writing_ || st.undoing()) {
            return {};
        }
        LOGOS_TRY_VOID(look(st));
        if (!watched_.contains(t.oid) || shape_.wanted.contains(t.oid)) {
            return {};
        }
        // Another catalog: the columns may stand in other places.
        LOGOS_TRY_VOID(!circuit_ ? fill(st, !anew()) : !reconciled_ ? reconcile(st) : Expected<void>{});
        if (t.oid != touching_) {
            touched_.insert(touching_ = t.oid);
        }
        return {};
    }

    Expected<void> changed(Storage& st, const Table& t, const Row* old, int64_t rid, const Row* row, int64_t now) override
    {
        // What is undone is told by back().
        if (!circuit_ || writing_ || st.undoing() || !watched_.contains(t.oid)) {
            return {};
        }
        const auto uses = uses_.find(t.oid);
        if (uses == uses_.end()) {
            return {};
        }
        for (const auto& [b, leaf]: uses->second) {
            const Base::Leaf& at = b->leaves[leaf];
            LOGOS_TRY(const bool was, words_of(*b, at, old, rid, was_));
            LOGOS_TRY(const bool is, words_of(*b, at, row, now, words_));
            if (was && is && was_ == words_) {
                continue;
            }
            if (was) {
                LOGOS_TRY_VOID(give(*b, was_, -1));
            }
            if (is) {
                LOGOS_TRY_VOID(give(*b, words_, 1));
            }
        }
        return {};
    }

    Expected<void> settle(Storage& st, Fill how, std::optional<int64_t> now) override
    {
        if (how != Fill::due) {
            return settle_at(st, how, now);
        }
        auto r = settle_at(st, how, now);
        failed_ = r ? std::string() : std::string(sql_message(r.error()));
        return r;
    }
    bool due(int64_t now) const noexcept override
    {
        return circuit_ ? next_ && *next_ <= now : !seen_ || shape_.timed;
    }
    std::optional<int64_t> next_due() const noexcept override { return next_; }

    Expected<void> settle_at(Storage& st, Fill how, std::optional<int64_t> now)
    {
        LOGOS_TRY_VOID(look(st));
        if (how == Fill::anew) {
            chill();
            time_ = TS_NOBEGIN;                  // the clock may have been far ahead
        }
        if (!circuit_) {
            if (shape_.wanted.empty()) {
                return {};
            }
            if (how == Fill::as_needed && !anew()) {
                LOGOS_TRY(const bool other, other_rows(st));
                if (!other) {
                    return {};
                }
            }
            if (how == Fill::due && !shape_.timed) {
                return {};
            }
            LOGOS_TRY_VOID(fill(st, how != Fill::anew && !anew(), now));
            if (how != Fill::due) {
                return {};
            }
        }
        if (shape_.wanted.empty()) {
            chill();
            return {};
        }
        if (!reconciled_) {
            LOGOS_TRY_VOID(reconcile(st));
        }
        now = now.value_or(view_clock());
        if (!pending_ && !(how == Fill::due && due(*now))) {
            return {};
        }
        LOGOS_TRY_VOID(step(st, now));
        return write(st);
    }

    Expected<void> keep(Storage& st) override
    {
        if (!st.keeps_view_state()) {
            return {};
        }
        const bool other = st.catalog_changed();                 // then any table may be another
        if (!circuit_) {
            return other && seen_ && shape_.wanted.empty() ? saved_.clear(st) : Expected<void>{};
        }
        if (!other && !unsaved()) {
            return {};
        }
        const auto mark = [&](uint64_t table) -> Expected<Hash128> {
            LOGOS_TRY(const auto m, st.rows_mark(table));
            return m.value_or(Hash128{});
        };
        std::optional<views::StoredState::Over> over;
        views::StoredState::Marks marks;
        if (other || saved_epoch_ != epoch_) {
            LOGOS_TRY(over, over_now(mark));
            if (saved_epoch_ == epoch_ && over->leaves == saved_.over().leaves) {
                for (const auto& [table, m]: over->marks) {
                    const auto was = saved_.over().marks.find(table);
                    if (was == saved_.over().marks.end() || was->second != m) {
                        marks.emplace(table, m);
                    }
                }
                over.reset();
                if (marks.empty() && !unsaved()) {
                    return {};
                }
            }
        }
        else {
            for (const uint64_t t: touched_) {
                if (saved_.over().marks.contains(t)) {
                    LOGOS_TRY(marks[t], mark(t));
                }
            }
            if (timed()) {
                marks[TIME_MARK] = time_mark();
            }
        }
        std::vector<views::StoredState::Beside> beside;
        for (auto& [oid, p]: programs_) {
            if (p.ids) {
                beside.push_back({places_name(p), &p.ids->rows()});
            }
        }
        // All is written when `over` is there; of what moved, some may be of views that are gone.
        std::vector<views::StoredState::Added> added;
        if (!over) {
            LOGOS_TRY(added, moved_rows(st));
        }
        LOGOS_TRY_VOID(saved_.write(st, *circuit_, beside, added, std::move(marks), std::move(over)));
        kept_ = true;
        return {};
    }

    std::optional<Storage::ViewCircuit> circuit() const override
    {
        if (!circuit_) {
            return std::nullopt;
        }
        Storage::ViewCircuit c = fills_;
        c.bytes = bytes();
        c.stored = saved_.stored();
        c.journal = saved_.journal();
        if (timed()) {
            c.time = time_;
            c.next_due = next_;
        }
        c.error = failed_;
        return c;
    }

    size_t rows(uint64_t view) const override
    {
        const auto v = programs_.find(view);
        return v == programs_.end() || !v->second.ids ? 0 : v->second.ids->size();
    }

    Expected<bool> watches_now(Storage& st, const Table& t) override
    {
        if (!writing_ && !st.undoing()) {
            LOGOS_TRY_VOID(look(st));
        }
        return !writing_ && watched_.contains(t.oid);
    }

    Mark start() const override { return {done_, 0, 0, 0, done_time_}; }
    Mark mark() const override { return {epoch_, circuit_ ? circuit_->history() : 0, moved_.size(), relocated_.size(), circuit_ ? time_ : TS_NOBEGIN}; }

    void rewritten(uint64_t table, Rewritten what) noexcept override
    {
        if (what != Rewritten::rids) {
            rewritten_.emplace(table, what);
        }
        const auto concerns = [&](const Base& b) {
            return what == Rewritten::numbers ? b.table == table : (b.sql || what == Rewritten::values) && std::ranges::contains(b.leaves, table, &Base::Leaf::table);
        };
        if (std::ranges::any_of(bases_, [&](const auto& b) { return concerns(b.second); }) || (what == Rewritten::values && programs_.contains(table))) {
            chill();
        }
    }

    void back(Storage& st, const Mark& m, std::span<const Relocated> rows) noexcept override
    {
        forget_draft();
        if (!circuit_) {
            return;
        }
        // Of rows that were at one RID after one another, the first is there at the mark, and came back last.
        Places places;
        for (const Relocated& x: rows) {
            places.insert_or_assign({x.table, x.from}, x.to);
        }
        if (!places.empty()) {
            relocated_.push_back(std::move(places));
        }
        if (rewind(m, true) && relocated_.size() > m.relocated && !relocate(st, m.relocated)) {
            chill();
        }
    }

    void finish(bool committed) noexcept override
    {
        if (committed && kept_) {
            saved_epoch_ = epoch_;
        }
        else if (committed && unsaved()) {
            saved_epoch_.reset();                // nobody asked to keep it: the next commit writes all that the store lacks
        }
        saved_.done(committed);
        kept_ = false;
        rewritten_.clear();
        touched_.clear();
        touching_ = 0;
        if (committed && circuit_ && !pending_) {
            while (circuit_->history()) {
                circuit_->forget_oldest();
            }
            for (const auto& [kinds, relation]: unread_) {
                circuit_->clear(relation);
            }
            idle_.append_range(std::exchange(unread_, {}));
            idle_.append_range(std::exchange(leaving_, {}));
            idle_groups_.append_range(std::exchange(leaving_groups_, {}));
        }
        else if (committed) {
            chill();
        }
        else {
            rewind(start(), false);
        }
        moved_.clear();
        relocated_.clear();
        moved_cells_.clear();
        done_ = epoch_;
        done_time_ = circuit_ ? time_ : TS_NOBEGIN;
        forget_draft();
    }

    // Whether there is something that the store does not have.
    bool unsaved() const noexcept override
    {
        return circuit_ && (circuit_->history() || !moved_.empty() || !touched_.empty() || saved_epoch_ != epoch_);
    }

    static Expected<void> check(Storage& st, const Table& view, QueryRef query);

private:
    using Places = std::map<std::pair<uint64_t, int64_t>, int64_t>;              // by a table and the RIDs that rows had: those they came back at

    // What of a catalog says which rows the incremental views have.
    struct Shape {
        bool timed{};                            // some may have now() in it: a look at the text
        std::map<uint64_t, Wanted> wanted;       // by the views' RIDs: the incremental ones, and what they read of others
        std::map<uint64_t, std::vector<uint64_t>> leaves;       // of the tables read: those with rows
    };

    // Rows between two looks at a cancel and at the memory taken.
    static constexpr size_t LOOK = 4096;

    std::unique_ptr<Circuit> circuit_;           // none: nothing was computed yet
    std::unique_ptr<Scalars> scalars_;           // its functions
    Shape shape_;                                // what the circuit is to have
    std::map<uint64_t, Loaded> programs_;        // the circuit's
    std::map<std::string, Base> bases_;
    std::unordered_map<size_t, uint64_t> view_of_;                              // by its output
    std::unordered_map<uint64_t, std::vector<std::pair<Base*, size_t>>> uses_;  // by a table with rows: the bases, their leaves
    std::vector<std::pair<std::vector<Kind>, size_t>> idle_, leaving_;          // relations of the circuit nobody uses, now or after the commit
    std::vector<std::pair<std::vector<Kind>, size_t>> unread_;                  // the bases' that leave: with rows, that nobody keeps up to date
    std::vector<Groups> idle_groups_, leaving_groups_;                          // groupings, likewise
    std::unordered_set<uint64_t> watched_;       // tables with rows that a view reads, and the incremental views' own
    struct Read {
        std::shared_ptr<const WritCtr> def;
        std::shared_ptr<const l3::ProgramQuery> query;
        uint64_t used{};
    };
    std::map<const WritCtr*, Read> read_;        // definitions, by the look that needed them last
    uint64_t looks_{};
    std::optional<CatalogMark> seen_;            // the catalog that shape_ and watched_ are of
    std::shared_ptr<const void> held_catalog_;   // it is there: no other has its address
    bool reconciled_{};                          // and the circuit's programs
    bool held_{}, pending_{};                    // the circuit was told to hold; it was given something
    bool writing_{};                             // the views' tables, by this
    uint64_t epoch_{}, done_{};                  // of what cannot be gone back over; the last transaction's
    struct Moved {                               // a view's row that came to or went from a RID
        uint64_t view;
        int64_t rid;
        int8_t sign;
        size_t cells;
    };
    std::vector<Moved> moved_;
    std::vector<Places> relocated_;              // by each of the transaction's ROLLBACK TOs
    std::vector<Word> moved_cells_;
    std::vector<Word> words_, was_;
    Storage* st_{};                              // while something runs
    std::optional<std::pair<std::string, std::string>> stopped_;   // what has ended it, SQLSTATE and message
    size_t given_{}, bytes_{};                   // rows since the memory was measured, and what it was
    size_t polled_{};                            // rows of the step that runs that were counted
    views::StoredState saved_;
    std::optional<uint64_t> saved_epoch_;        // what the store has and the history's steps make what there is, if epoch_ is this
    bool kept_{};                                // written by this transaction
    std::set<uint64_t> touched_;                 // tables with rows that it wrote to
    std::set<std::pair<uint64_t, Rewritten>> rewritten_;   // tables that DDL made others in what the catalog's look does not show
    uint64_t touching_{};
    bool restoring_{};                           // the bases get their rows from the store
    Storage::ViewCircuit fills_;                 // of it the counts
    // The views' time, of the last step. That of the last transaction's end, and that which the circuit was made with: if there was
    // none at a mark, it goes back to this.
    int64_t time_{TS_NOBEGIN}, done_time_{TS_NOBEGIN}, made_time_{TS_NOBEGIN};
    std::optional<int64_t> next_;                // when the next row comes or goes by the time
    std::string failed_;                         // the last step by the clock

    bool timed() const noexcept
    {
        return std::ranges::any_of(programs_, [](const auto& p) { return !p.second.dues.empty(); });
    }
    // Among the tables' marks: the time that the state is of. No relation has this RID.
    static constexpr uint64_t TIME_MARK = 0;
    Hash128 time_mark() const noexcept { return {uint64_t(time_), 0}; }

    static Name places_name(const Loaded& p) { return name_of("rows of " + p.key); }
    static Name name_of(std::string_view text) { return block_hash({reinterpret_cast<const uint8_t*>(text.data()), text.size()}); }

    template <typename Fn>
    Expected<views::StoredState::Over> over_now(Fn&& mark) const
    {
        views::StoredState::Over over;
        for (const auto& [key, b]: bases_) {
            auto& leaves = over.leaves[key];
            for (const auto& l: b.leaves) {
                leaves.push_back(l.table);
                if (!over.marks.contains(l.table)) {
                    LOGOS_TRY(over.marks[l.table], mark(l.table));
                }
            }
        }
        for (const auto& [oid, p]: programs_) {
            if (p.ids && !over.marks.contains(oid)) {
                LOGOS_TRY(over.marks[oid], mark(oid));
            }
        }
        if (timed()) {
            over.marks[TIME_MARK] = time_mark();
        }
        return over;
    }

    // What the transaction did to the views' rows.
    Expected<std::vector<views::StoredState::Added>> moved_rows(Storage& st) const
    {
        struct Of {
            std::vector<Word> cells;
            std::vector<int64_t> signs;
        };
        std::map<uint64_t, Of> by_view;
        for (const Moved& m: moved_) {
            Of& to = by_view[m.view];
            const auto cells = std::span(moved_cells_).subspan(m.cells, programs_.at(m.view).width());
            to.cells.insert(to.cells.end(), cells.begin(), cells.end());
            to.cells.push_back(flow::word_of_int(m.rid));
            to.signs.push_back(m.sign);
        }
        std::vector<views::StoredState::Added> r;
        for (const auto& [view, of]: by_view) {
            const Loaded& p = programs_.at(view);
            LOGOS_TRY(auto sorted, views::SortedRows::of(p.width() + 1, of.cells, of.signs, [&] { return st.poll(); }));
            r.push_back({places_name(p), std::move(sorted)});
        }
        return r;
    }

    static std::vector<Kind> kinds_of(const Base& b)
    {
        std::vector<Kind> r;
        if (b.sql) {
            return b.sql->kinds;
        }
        for (const auto& c: b.columns) {
            r.push_back(c.kind);
        }
        return r;
    }

    void chill() noexcept
    {
        if (circuit_) {
            epoch_++;
        }
        circuit_.reset();
        next_.reset();
        scalars_.reset();
        programs_.clear();
        bases_.clear();
        view_of_.clear();
        uses_.clear();
        idle_.clear();
        leaving_.clear();
        unread_.clear();
        idle_groups_.clear();
        leaving_groups_.clear();
        moved_.clear();
        moved_cells_.clear();
        relocated_.clear();
        saved_.forget();
        saved_epoch_.reset();
        kept_ = false;
        held_ = pending_ = reconciled_ = false;
        given_ = bytes_ = 0;
    }

    // Where a row is that was at `rid` when there were `from` of relocated_. A RID may be another row's in the meantime, so one goes from each to the next.
    int64_t place_now(uint64_t table, int64_t rid, size_t from) const noexcept
    {
        for (; from < relocated_.size(); from++) {
            if (const auto at = relocated_[from].find({table, rid}); at != relocated_[from].end()) {
                rid = at->second;
            }
        }
        return rid;
    }

    // The circuit and the views' RIDs as they were at the mark, but for rows that are `elsewhere`; false: it is thrown away, as there is no way.
    // After a ROLLBACK of all they are where they were first.
    bool rewind(const Mark& m, bool elsewhere) noexcept
    {
        if (!circuit_) {
            return false;                        // what is computed next is of a later time
        }
        time_ = m.time == TS_NOBEGIN ? made_time_ : m.time;
        bool ok = m.epoch == epoch_;
        if (ok && held_) {
            ok = bool(circuit_->drop());
            held_ = pending_ = false;
        }
        while (ok && circuit_->history() > m.steps) {
            ok = bool(circuit_->back());
        }
        if (!ok) {
            chill();
            return false;
        }
        std::map<std::pair<uint64_t, int64_t>, std::vector<Word>> left;       // the rows of the mark that left their RIDs since
        while (moved_.size() > m.rids) {
            const Moved x = moved_.back();
            moved_.pop_back();
            Loaded& v = programs_.at(x.view);
            const std::span<const Word> row(moved_cells_.data() + x.cells, v.width());
            v.ids->change(row, x.rid, -x.sign);
            if (elsewhere && x.sign > 0) {
                left.erase({x.view, x.rid});     // it came since
            }
            else if (elsewhere) {
                left.insert_or_assign({x.view, x.rid}, std::vector<Word>(row.begin(), row.end()));
            }
            moved_cells_.resize(x.cells);
        }
        for (const auto& [at, row]: left) {
            const auto [view, rid] = at;
            if (const int64_t is = place_now(view, rid, m.relocated); is != rid) {
                move(view, programs_.at(view), row, rid, -1);
                move(view, programs_.at(view), row, is, 1);
            }
        }
        if (!settle_places()) {
            chill();
            return false;
        }
        find_next();
        return true;
    }

    Expected<void> settle_places()
    {
        for (auto& [oid, p]: programs_) {
            if (p.ids) {
                LOGOS_TRY_VOID(p.ids->settle());
            }
        }
        return {};
    }

    // The row's strings are the pool's.
    static void own(Row& row, TextPool& texts)
    {
        for (Value& v: row) {
            if (v.null) {
                continue;
            }
            if (has_bytes(v.type)) {
                v.s = texts.keep(std::string(v.s));
            }
            else if (v.type == TypeId::numeric && v.n.is_long) {
                v.n.lng.bytes = texts.keep(std::string(v.n.lng.bytes, v.n.lng.size)).data();
            }
        }
    }

    // The circuit has rows by the RIDs that they had at the mark: they are given to it by those that they have now.
    bool relocate(Storage& st, size_t mark) noexcept
    {
        const auto all = [&]() -> Expected<void> {
            std::set<std::pair<uint64_t, int64_t>> had;
            for (size_t i = mark; i < relocated_.size(); i++) {
                for (const auto& [from, to]: relocated_[i]) {
                    had.insert(from);
                }
            }
            for (const auto& [table, from]: had) {
                const auto uses = uses_.find(table);
                const auto t = uses == uses_.end() ? nullptr : st.catalog().table_of_rid(table);
                const int64_t at = place_now(table, from, mark);
                if (!t || at == from) {
                    continue;
                }
                std::optional<Row> row;
                TextPool texts;
                LOGOS_TRY_VOID(st.fetch(*t, std::span(&at, 1), [&](int64_t, RowRef is) -> Expected<bool> {
                    row.emplace(is.begin(), is.end());
                    own(*row, texts);
                    return true;
                }));
                for (const auto& [b, leaf]: uses->second) {
                    if (!row || !b->rid) {
                        continue;
                    }
                    LOGOS_TRY(const bool was, words_of(*b, b->leaves[leaf], &*row, from, was_));
                    if (!was || !circuit_->contains(b->relation, was_)) {
                        continue;                // the RID was not a row's then
                    }
                    LOGOS_TRY(const bool is, words_of(*b, b->leaves[leaf], &*row, at, words_));
                    (void)is;
                    LOGOS_TRY_VOID(give(*b, was_, -1));
                    LOGOS_TRY_VOID(give(*b, words_, 1));
                }
            }
            if (!pending_) {
                return {};
            }
            LOGOS_TRY_VOID(step(st, {}));
            return write(st);
        };
        return bool(all());
    }

    // A transaction's own catalog is no other's.
    void forget_draft() noexcept
    {
        if (seen_ && seen_->session) {
            seen_.reset();
        }
    }

    // ---- The catalog

    // A program; or of an SQL query the relations that it names, with their columns.
    Expected<std::shared_ptr<const l3::ProgramQuery>> read(const Catalog& c, const std::shared_ptr<const WritCtr>& def)
    {
        auto& r = read_[def.get()];
        r.used = looks_;
        if (!r.query) {
            LOGOS_TRY(auto q, l3::program_query(*def));
            if (!q.plain) {
                LOGOS_TRY(auto refs, l3::refs_of(*def, l3::DefKind::query, c));
                std::ranges::sort(refs);
                for (const auto& x: refs) {
                    if (q.reads.empty() || q.reads.back().rid != x.rid) {
                        q.reads.push_back({x.rid, {}});
                    }
                    auto& columns = q.reads.back().attnums;
                    if (x.attnum && (columns.empty() || columns.back() != x.attnum)) {
                        columns.push_back(x.attnum);
                    }
                }
            }
            r.def = def;
            r.query = std::make_shared<const l3::ProgramQuery>(std::move(q));
        }
        return r.query;
    }

    static const View* view_of(const Catalog& c, uint64_t oid)
    {
        for (const auto& [key, v]: c.views) {
            if (v.oid == oid) {
                return &v;
            }
        }
        return nullptr;
    }

    // A catalog looked through.
    struct Looking {
        const Catalog& catalog;
        Shape& shape;
        std::unordered_map<uint64_t, const Table*> tables{};
        std::unordered_multimap<uint64_t, const Table*> parts{};
        std::vector<uint64_t> todo{};
    };

    Expected<Shape> shape_of(const Catalog& c)
    {
        Shape s;
        Looking l{c, s};
        for (const auto& [key, t]: c.tables) {
            if (t->matview() && t->populated && t->incremental()) {
                LOGOS_TRY(auto q, read(c, t->mv_def));
                s.wanted.emplace(t->oid, Wanted{t->name, true, t->mv_def, std::move(q), t->mv_query, t->mv_def_text});
                l.todo.push_back(t->oid);
            }
        }
        if (l.todo.empty()) {
            return s;
        }
        for (const auto& [key, t]: c.tables) {
            l.tables.emplace(t->oid, t.get());
            if (t->part_parent) {
                l.parts.emplace(t->part_parent, t.get());
            }
        }
        while (!l.todo.empty()) {
            Wanted& w = s.wanted.at(l.todo.back());
            l.todo.pop_back();
            const auto is = w.is;
            std::set<uint64_t> through;
            LOGOS_TRY_VOID(reads(l, w, *is, through));
        }
        s.timed = std::ranges::any_of(s.wanted, [](const auto& w) {
            constexpr std::string_view names[] = {"now(", "current_timestamp", "transaction_timestamp", "clock_timestamp"};
            std::string text = w.second.stamp;
            std::ranges::transform(text, text.begin(), [](unsigned char c) { return char(std::tolower(c)); });
            return std::ranges::any_of(names, [&](std::string_view n) { return text.contains(n); });
        });
        return s;
    }

    // What `q` reads, that is `w`'s query, or one of a view under it. An SQL query has the queries of the views under it in it.
    Expected<void> reads(Looking& l, Wanted& w, const l3::ProgramQuery& q, std::set<uint64_t>& through)
    {
        Shape& s = l.shape;
        for (const auto& r: q.reads) {
            if (!w.is->plain) {
                w.stamp += std::format(";{}", r.rid);
            }
            if (s.wanted.contains(r.rid)) {
                if (l.tables.contains(r.rid) || w.is->plain) {
                    continue;
                }
            }
            if (const auto at = l.tables.find(r.rid); at != l.tables.end()) {
                const Table& t = *at->second;
                if (t.matview() && !t.populated) {
                    return sql_error_hint("55000", std::format("materialized view \"{}\" has not been populated", t.name),
                                          std::format("The incremental materialized view \"{}\" reads it. Use the REFRESH MATERIALIZED VIEW command.", w.name));
                }
                if (t.rls) {
                    return sql_error_detail("0A000", std::format("table \"{}\" cannot have row security", t.name),
                                            std::format("The incremental materialized view \"{}\" reads it: which rows it has would depend on who writes.", w.name));
                }
                if (!w.is->plain) {
                    // What a rule has of a table beside its rows.
                    w.stamp += std::format("({}{}", t.cluster < 0 ? 0 : attnum_of(t, t.cluster), t.part_spec ? "p" : "");
                    for (const int32_t a: r.attnums) {
                        const int c = column_at(t, int16_t(a));
                        if (c >= 0) {
                            const Column& x = t.cols[size_t(c)];
                            w.stamp += std::format(",{}:{}.{}.{}.{}{}", a, int(x.type.id), int(x.type.elem), x.type.mod, x.type.coll, x.not_null ? "!" : "");
                        }
                    }
                    w.stamp += ')';
                }
                if (s.leaves.contains(r.rid)) {
                    continue;
                }
                auto& leaves = s.leaves[r.rid];
                std::vector<const Table*> of{&t};
                while (!of.empty()) {
                    const Table* const x = of.back();
                    of.pop_back();
                    if (!x->part_spec) {
                        leaves.push_back(x->oid);
                        continue;
                    }
                    const auto [from, to] = l.parts.equal_range(x->oid);
                    for (auto p = from; p != to; ++p) {
                        of.push_back(p->second);
                    }
                }
                std::ranges::sort(leaves);
            }
            else if (const View* v = view_of(l.catalog, r.rid)) {
                LOGOS_TRY(auto q, read(l.catalog, v->def));
                if (w.is->plain) {
                    s.wanted.emplace(r.rid, Wanted{v->name, false, v->def, std::move(q), v->query, v->def_text});
                    l.todo.push_back(r.rid);
                }
                else if (through.insert(r.rid).second) {
                    w.stamp += '[' + v->def_text;
                    LOGOS_TRY_VOID(reads(l, w, *q, through));
                    w.stamp += ']';
                }
            }
            else if (w.is->plain) {
                return sql_error("XX000", std::format("the incremental view \"{}\" reads relation {}, which is not there", w.name, r.rid));
            }
        }
        return {};
    }

    static bool same(const Wanted& a, const Wanted& b)
    {
        return a.kept == b.kept && a.is->plain == b.is->plain
               && (a.is->plain ? a.def == b.def || (a.is->text == b.is->text && a.is->reads == b.is->reads) : a.stamp == b.stamp);
    }

    // The incremental views there are for who holds the writer, and the tables they read.
    Expected<void> look(Storage& st)
    {
        const CatalogMark now = st.catalog_mark();
        if (seen_ == now) {
            return {};
        }
        looks_++;
        LOGOS_TRY(shape_, shape_of(st.catalog().cat()));
        std::erase_if(read_, [&](const auto& r) { return r.second.used != looks_; });
        watched_.clear();
        for (const auto& [oid, w]: shape_.wanted) {
            if (w.kept) {
                watched_.insert(oid);
            }
        }
        for (const auto& [oid, leaves]: shape_.leaves) {
            watched_.insert(leaves.begin(), leaves.end());
        }
        seen_ = now;
        held_catalog_ = now.session ? nullptr : st.catalog_held();
        reconciled_ = false;
        return {};
    }

    // Whether this transaction's DDL gave some view other rows, no table having had a change: a partition attached, a view
    // under it replaced. For when there is no circuit; with one, reconcile() sees it.
    Expected<bool> other_rows(Storage& st)
    {
        if (!st.catalog_changed()) {
            return false;
        }
        LOGOS_TRY(const Shape was, shape_of(st.committed_catalog()));
        for (const auto& [oid, w]: shape_.wanted) {
            if (const auto b = was.wanted.find(oid); b != was.wanted.end() && !same(w, b->second)) {
                return true;
            }
        }
        for (const auto& [oid, leaves]: shape_.leaves) {
            if (const auto b = was.leaves.find(oid); b != was.leaves.end() && leaves != b->second) {
                return true;
            }
        }
        return false;
    }

    static Unexpected not_kept(std::string_view view, std::string_view what, std::string_view is)
    {
        return sql_error_detail_hint("0A000", std::format("an incremental materialized view cannot read \"{}\" yet: it is {}", what, is),
                                     std::format("The view is \"{}\".", view),
                                     "It reads tables and views. Without incremental = true the view is filled by REFRESH "
                                     "MATERIALIZED VIEW.");
    }

    // The tables with rows of one that is read.
    std::vector<std::shared_ptr<const Table>> leaves_of(Storage& st, uint64_t table) const
    {
        std::vector<std::shared_ptr<const Table>> r;
        if (const auto of = shape_.leaves.find(table); of != shape_.leaves.end()) {
            for (const uint64_t l: of->second) {
                r.push_back(st.catalog().table_of_rid(l));
            }
        }
        return r;
    }

    // Where the columns of `table` are in `t`, a partition of it, or one no more: by their names, for a detached one has attnums of its own.
    static Expected<Base::Leaf> leaf_of(const Table& table, const Table& t, std::span<const int32_t> attnums)
    {
        Base::Leaf l{t.oid, {}};
        for (const int32_t a: attnums) {
            const int c = column_at(table, int16_t(a));
            l.at.push_back(c < 0 ? -1 : t.find(table.cols[size_t(c)].name));
            if (l.at.back() < 0) {
                return sql_error("XX000", std::format("a column that an incremental view reads of \"{}\" is not in \"{}\"", table.name, t.name));
            }
        }
        return l;
    }

    // Whether tables that the views read were made others in this transaction, so that nothing kept of them is right.
    bool anew() const noexcept
    {
        return std::ranges::any_of(rewritten_, [&](const auto& r) {
            return r.second == Rewritten::values ? watched_.contains(r.first) : shape_.leaves.contains(r.first);
        });
    }

    void index_uses()
    {
        uses_.clear();
        for (auto& [key, b]: bases_) {
            for (size_t i = 0; i < b.leaves.size(); i++) {
                uses_[b.leaves[i].table].emplace_back(&b, i);
            }
        }
    }

    // The circuit's programs are made the catalog's.
    Expected<void> reconcile(Storage& st)
    {
        reconciled_ = true;
        // What is gone or another now, and what reads it.
        std::set<uint64_t> out;
        for (auto& [oid, p]: programs_) {
            const auto w = shape_.wanted.find(oid);
            if (w != shape_.wanted.end() && same(w->second, p.is)) {
                p.is = w->second;
            }
            else {
                out.insert(oid);
            }
        }
        for (bool more = !out.empty(); more;) {
            more = false;
            for (const auto& [oid, p]: programs_) {
                if (!out.contains(oid) && std::ranges::any_of(p.programs, [&](uint64_t r) { return out.contains(r); })) {
                    more = out.insert(oid).second;
                }
            }
        }
        const bool in = std::ranges::any_of(shape_.wanted, [&](const auto& w) { return !programs_.contains(w.first) || out.contains(w.first); });
        if (out.empty() && !in) {
            return leaves_now(st);
        }
        if (out.size() == programs_.size()) {
            return fill_anew(st);
        }
        // Rules do not go back with the steps: ROLLBACK means to fill again.
        LOGOS_TRY_VOID(leaves_now(st));
        epoch_++;
        const Runs runs(*this, st);
        circuit_->set_history(false);
        held_ = false;
        const auto change = [&]() -> Expected<void> {
            for (const uint64_t oid: out) {
                Loaded& p = programs_.at(oid);
                for (const auto& r: p.rules) {
                    LOGOS_TRY(const auto took, circuit_->change_rule(r, -1));
                    (void)took;
                }
                scalars_->forget(oid);
                for (const auto& b: p.bases) {
                    if (Base& of = bases_.at(b); --of.readers == 0) {
                        circuit_->set_key(of.relation, {});
                    }
                }
                for (const auto& o: p.own) {
                    circuit_->set_key(o.second, {});
                }
                for (const auto& g: p.groups) {
                    circuit_->set_key(g.of, {});
                    circuit_->set_key(g.relation, {});
                }
                view_of_.erase(p.output);
                leaving_.append_range(std::move(p.own));
                leaving_groups_.append_range(std::move(p.groups));
                programs_.erase(oid);
            }
            for (const auto& [oid, w]: shape_.wanted) {
                LOGOS_TRY_VOID(load(st, oid));
            }
            // From here nobody tells what a table without readers has: a view of this transaction that reads it reads it anew.
            for (auto b = bases_.begin(); b != bases_.end();) {
                if (b->second.readers) {
                    ++b;
                    continue;
                }
                unread_.emplace_back(kinds_of(b->second), b->second.relation);
                b = bases_.erase(b);
            }
            index_uses();
            return step(st, view_clock());
        };
        if (auto r = change(); !r) {
            chill();
            return r;
        }
        circuit_->set_history(true);
        return write(st);
    }

    Expected<void> fill_anew(Storage& st)
    {
        chill();
        return fill(st, false);
    }

    // The tables with rows that the bases have now: partitions come and go.
    Expected<void> leaves_now(Storage& st)
    {
        const Runs runs(*this, st);
        bool same = true;
        const auto another = [&] {
            epoch_ += same ? 1 : 0;              // the leaves here do not go back: ROLLBACK means to fill again
            same = false;
        };
        for (auto& [key, b]: bases_) {
            const auto t = st.catalog().table_of_rid(b.table);
            if (!t || !shape_.leaves.contains(b.table)
                || std::ranges::any_of(b.attnums, [&](int32_t c) { return column_at(*t, int16_t(c)) < 0; })) {
                continue;                        // it goes with what reads it
            }
            const auto now = leaves_of(st, b.table);
            std::vector<Base::Leaf> leaves;
            for (const auto& l: now) {
                LOGOS_TRY(auto leaf, leaf_of(*t, *l, b.attnums));
                leaves.push_back(std::move(leaf));
                if (std::ranges::find(b.leaves, l->oid, &Base::Leaf::table) == b.leaves.end()) {
                    another();
                    LOGOS_TRY_VOID(give_all(st, b, leaves.back(), 1));
                }
            }
            for (const auto& l: b.leaves) {
                if (std::ranges::find(leaves, l.table, &Base::Leaf::table) == leaves.end()) {
                    another();
                    if (const auto gone = st.catalog().table_of_rid(l.table)) {      // a dropped one's rows went before it
                        LOGOS_TRY(const auto leaf, leaf_of(*t, *gone, b.attnums));
                        LOGOS_TRY_VOID(give_all(st, b, leaf, -1));
                    }
                }
            }
            b.leaves = std::move(leaves);
        }
        index_uses();
        return {};
    }

    // ---- What runs long

    // While it lives the circuit may ask whether to go on.
    struct Runs {
        Keeper& k;
        Storage* before;
        Runs(Keeper& keeper, Storage& st): k(keeper), before(std::exchange(keeper.st_, &st)) {}
        ~Runs()
        {
            k.st_ = before;
            if (!before) {
                k.stopped_.reset();
            }
        }
        Runs(const Runs&) = delete;
        Runs& operator=(const Runs&) = delete;
    };

    size_t bytes() const
    {
        size_t n = circuit_ ? circuit_->bytes() : 0;
        for (const auto& [oid, p]: programs_) {
            n += p.ids ? p.ids->bytes() : 0;
        }
        return n;
    }

    Expected<void> go_on(size_t rows)
    {
        if (!st_) {
            return {};
        }
        // The thread's others have their turns here, while a step is taken back too. A cancel is told once: it is kept for
        // the circuit, which may have to go on for a while.
        const auto go = st_->poll();
        if (!go && !stopped_) {
            stopped_.emplace(std::string(sqlstate(go.error())), sql_message(go.error()));
        }
        if (stopped_) [[unlikely]] {
            return sql_error(stopped_->first, stopped_->second);
        }
        given_ += rows;
        return enough();
    }
    Expected<void> enough()
    {
        const size_t most = st_->incremental_work_mem();
        // A row is some tens of bytes wherever it is kept: when enough of them came to matter.
        if (given_ * 64 + bytes_ < most) {
            return {};
        }
        return measure(most);
    }
    Expected<void> measure(size_t most)
    {
        bytes_ = bytes();
        given_ = 0;
        if (bytes_ <= most) {
            return {};
        }
        std::string names;
        size_t n = 0;
        for (const auto& [oid, w]: shape_.wanted) {
            if (w.kept && n++ < 5) {
                names += std::format("{}\"{}\"", names.empty() ? "" : ", ", w.name);
            }
        }
        return sql_error_detail_hint("53400", std::format("the incremental materialized views take more than incremental_work_mem, {} kB", most / 1024),
                                     std::format("{} {}{}.", n == 1 ? "The view is" : "The views are", names, n > 5 ? " and others" : ""),
                                     "Raise incremental_work_mem, or make a view that is filled by REFRESH MATERIALIZED VIEW.");
    }

    // `now`: the views' time, if it has gone on; what is due by then is of this step. None: it stands.
    Expected<void> step(Storage& st, std::optional<int64_t> now)
    {
        const Runs runs(*this, st);
        const int64_t was = time_;
        if (now && *now > time_) {
            for (const auto& [oid, p]: programs_) {
                for (const auto& [relation, shift]: p.dues) {
                    if (!held_) {
                        circuit_->hold();
                        held_ = true;
                    }
                    LOGOS_TRY_VOID(circuit_->touch(relation, flow::word_of_int(views::come_by(time_, shift)), flow::word_of_int(views::come_by(*now, shift))));
                }
            }
            time_ = *now;
        }
        held_ = pending_ = false;                // an error takes back what was given too
        polled_ = 0;
        const Scalars::Running on(*scalars_, st);
        if (auto r = circuit_->step(); !r) {
            time_ = was;
            return r;
        }
        find_next();
        return go_on(size_t(circuit_->stats().rows) - polled_);
    }
    void find_next()
    {
        next_.reset();
        for (const auto& [oid, p]: programs_) {
            for (const auto& [relation, shift]: p.dues) {
                const auto w = circuit_->next_group(relation, flow::word_of_int(views::come_by(time_, shift)));
                const int64_t moment = w ? flow::int_of_word(*w) : TS_NOEND;
                int64_t at;
                if (moment != TS_NOEND && !__builtin_sub_overflow(moment, shift, &at) && (!next_ || at < *next_)) {
                    next_ = at;
                }
            }
        }
    }

    // ---- Values and words

    // false: the row is not there, or left out for a NULL.
    Expected<bool> words_of(const Base& b, const Base::Leaf& leaf, const Row* row, int64_t rid, std::vector<Word>& out)
    {
        out.clear();
        if (!row) {
            return false;
        }
        const std::vector<int>& at = leaf.at;
        if (b.sql) {
            scalars_->cells().row(*b.sql, out, [&](size_t i) -> const Value& { return (*row)[size_t(at[i])]; });
            if (b.rid) {
                out[*b.rid] = flow::word_of_int(rid);
            }
            if (b.oid) {
                out[*b.oid] = flow::word_of_int(int64_t(leaf.table));
            }
            return true;
        }
        for (size_t i = 0; i < at.size(); i++) {
            const Base::Column& c = b.columns[i];
            const Value& v = (*row)[size_t(at[i])];
            if (v.null) {
                if (c.null == Null::out) {
                    return false;
                }
                if (c.null == Null::only || c.null == Null::asked) {
                    out.push_back(flow::word_of_int(1));
                    continue;
                }
                if (c.null == Null::unsaid) {
                    return sql_error("22004", std::format("a column that an incremental view reads is NULL, and its program does not say what that means"));
                }
                out.push_back(c.kind == Kind::symbol ? circuit_->symbols().intern(c.text) : c.word);
                continue;
            }
            if (c.null == Null::only) {
                return false;
            }
            if (c.null == Null::asked) {
                out.push_back(flow::word_of_int(0));
                continue;
            }
            if (!c.own) {
                out.push_back(word_of(c.kind, v));
                continue;
            }
            texts_.clear();
            LOGOS_TRY(const Value is, to_datalog(c.type, v, texts_));
            out.push_back(word_of(c.kind, is));
        }
        return true;
    }
    TextPool texts_;                             // of a value on its way
    Word word_of(Kind k, const Value& v)
    {
        return k == Kind::symbol ? circuit_->symbols().intern(v.s) : k == Kind::float_ ? flow::word_of_real(v.f) : flow::word_of_int(v.i);
    }
    Expected<void> values_of(const Loaded& v, std::span<const Word> words, Row& out) const { return scalars_->cells().values(v.layout, words, out); }

    Expected<void> give(const Base& b, std::span<const Word> row, int64_t weight)
    {
        if (!held_) {
            circuit_->hold();
            held_ = true;
        }
        pending_ = true;
        return circuit_->change(b.relation, row, weight);
    }

    // All the rows of a table with rows.
    Expected<void> give_all(Storage& st, const Base& b, const Base::Leaf& leaf, int64_t weight)
    {
        const auto t = st.catalog().table_of_rid(leaf.table);
        if (!t) {
            return {};
        }
        std::vector<uint8_t> used(t->cols.size());
        for (const int c: leaf.at) {
            used[size_t(c)] = 1;
        }
        size_t n = 0;
        return st.stream(*t, [&](int64_t rid, RowRef row) -> Expected<bool> {
            if (++n % LOOK == 0) {
                LOGOS_TRY_VOID(go_on(LOOK));
            }
            row_.assign(row.begin(), row.end());
            LOGOS_TRY(const bool is, words_of(b, leaf, &row_, rid, words_));
            if (is) {
                LOGOS_TRY_VOID(give(b, words_, weight));
            }
            return true;
        }, &used);
    }
    Row row_;

    // ---- Programs in and out

    Expected<size_t> relation(std::string name, std::vector<Kind> kinds)
    {
        const auto same = std::ranges::find(idle_, kinds, &std::pair<std::vector<Kind>, size_t>::first);
        if (same != idle_.end()) {
            const size_t r = same->second;
            idle_.erase(same);
            return r;
        }
        return circuit_->add_relation({std::move(name), std::move(kinds)});
    }

    Expected<std::string> base(Storage& st, const l3::ProgramQuery::Read& read, const DatalogTable& t, const Wanted& w)
    {
        std::string key = std::to_string(read.rid);
        const auto table = st.catalog().table_of_rid(read.rid);
        Base b;
        b.table = read.rid;
        b.attnums = read.attnums;
        for (size_t i = 0; i < t.columns.size(); i++) {
            const auto& c = t.columns[i];
            const int at = column_at(*table, int16_t(read.attnums[i]));
            const TypeId type = at < 0 ? TypeId::unknown : c.tells() ? TypeId::boolean : table->cols[size_t(at)].type.id;
            const auto kind = datalog_kind(type);
            if (!kind) {
                return sql_error("XX000", std::format("the incremental view \"{}\": column {} of \"{}\"", w.name, c.name, table->name));
            }
            Base::Column x{type, !datalog_domain(type).empty(), *kind, c.null, {}};
            key += std::format(",{}{}", read.attnums[i], c.null == Null::out ? "n" : c.null == Null::only ? "z" : c.null == Null::asked ? "q" : "");
            if (c.null == Null::value) {
                const std::string& text = c.value->text;
                if (*kind == Kind::symbol) {
                    x.text = text;
                }
                else {
                    x.word = literal_word(*kind, *c.value);
                }
                key += std::format("v{}:{}", text.size(), text);
            }
            b.columns.push_back(std::move(x));
        }
        LOGOS_TRY_VOID(base(st, key, std::move(b), table->name));
        return key;
    }
    // One more reader of the base, which is made and filled if it is the first.
    Expected<const Base*> base(Storage& st, const std::string& key, Base b, const std::string& name)
    {
        const auto [at, is_new] = bases_.try_emplace(key, std::move(b));
        Base& is = at->second;
        if (is_new) {
            LOGOS_TRY(is.relation, relation(name, kinds_of(is)));
            const auto table = st.catalog().table_of_rid(is.table);
            const auto leaves = leaves_of(st, is.table);
            for (const auto& l: leaves) {
                LOGOS_TRY(auto leaf, leaf_of(*table, *l, is.attnums));
                is.leaves.push_back(std::move(leaf));
                if (!restoring_) {
                    LOGOS_TRY_VOID(give_all(st, is, is.leaves.back(), 1));
                }
            }
        }
        if (is.readers++ == 0) {
            circuit_->set_key(is.relation, "table " + key);
        }
        return &is;
    }

    // Columns of a table as SQL reads them.
    Expected<RowsAt> table_rows(Storage& st, uint64_t rid, std::span<const int> columns, Loaded& p)
    {
        const auto t = st.catalog().table_of_rid(rid);
        if (!t || !shape_.leaves.contains(rid)) {
            return sql_error("XX000", std::format("the incremental view \"{}\" reads relation {}, which is not there", p.is.name, rid));
        }
        std::vector<SqlType> types;
        std::vector<bool> nullable;
        std::string key = std::format("sql{}", rid);
        Base b;
        b.table = rid;
        for (const int c: columns) {
            const Column& x = t->cols.at(size_t(c));
            types.push_back(x.type);
            nullable.push_back(!x.not_null);
            b.attnums.push_back(attnum_of(*t, size_t(c)));
            key += std::format(",{}{}", b.attnums.back(), x.not_null ? "!" : "");
        }
        Layout l = Layout::of(types, nullable);
        // A clustered table's RIDs are its keys.
        const auto key_at = std::ranges::find(columns, t->cluster);
        if (t->cluster >= 0 && !t->part_spec && key_at != columns.end()) {
            l.ids.push_back(size_t(key_at - columns.begin()));
        }
        else {
            b.rid = l.kinds.size();
            l.ids.push_back(l.kinds.size());
            l.kinds.push_back(Kind::number);
        }
        if (t->part_spec) {
            b.oid = l.kinds.size();
            l.ids.push_back(l.kinds.size());
            l.kinds.push_back(Kind::number);
        }
        b.sql = l;
        LOGOS_TRY(const Base* is, base(st, key, std::move(b), t->name));
        p.bases.push_back(std::move(key));
        return RowsAt{is->relation, std::move(l)};
    }

    Expected<size_t> own(Loaded& p, const std::string& name, const std::vector<Kind>& kinds)
    {
        LOGOS_TRY(const size_t id, relation(name, kinds));
        p.own.emplace_back(kinds, id);
        circuit_->set_key(id, std::format("{} #{}", p.key, p.made++));
        return id;
    }
    // A grouping with these rows.
    Expected<std::pair<size_t, size_t>> own(Loaded& p, const std::vector<Kind>& from, circuit::Grouping grouping)
    {
        Groups g{from, grouping.values, grouping.extremes, grouping.group, 0, 0};
        if (const auto same = std::ranges::find_if(idle_groups_, [&](const Groups& x) { return x.like(g); }); same != idle_groups_.end()) {
            g = std::move(*same);
            idle_groups_.erase(same);
            circuit_->set_grouping(g.relation, std::move(grouping));
        }
        else {
            g.of = circuit_->add_relation({grouping.name + " rows", from});
            g.relation = circuit_->add_grouping(g.of, std::move(grouping));
        }
        p.groups.push_back(g);
        circuit_->set_key(g.of, std::format("{} #{} rows", p.key, p.made));
        circuit_->set_key(g.relation, std::format("{} #{}", p.key, p.made++));
        return std::pair(g.of, g.relation);
    }
    static Unexpected wrong(const Wanted& w, const DatalogError& e)
    {
        return sql_error(e.code, std::format("incremental materialized view \"{}\": {}", w.name, e.what));   // CREATE said it with its place
    }
    Expected<void> take(Loaded& p, const Wanted& w, ee::Rule rule)
    {
        const auto took = circuit_->change_rule(rule, 1);
        if (!took) {
            return wrong(w, datalog_error(took.error()));
        }
        p.rules.push_back(std::move(rule));
        return {};
    }

    // Rows that a program reads by a .table: a relation of the circuit, and which of its cells.
    struct From {
        size_t relation;
        std::vector<Kind> kinds;
        std::vector<size_t> columns;
    };

    // The rules of the program, over these; its output.
    Expected<RowsAt> run_program(DatalogView v, const std::vector<From>& from, const Wanted& w, Loaded& p)
    {
        const std::string output = v.program.rels[size_t(v.output)].name;
        auto a = ee::analyse(std::move(v.program));
        if (!a) {
            return wrong(w, datalog_error(a.error()));
        }
        ee::Program& is = a->program;
        std::vector<std::optional<size_t>> ids(is.rels.size());
        for (size_t i = 0; i < from.size(); i++) {
            const auto rel = size_t(is.find_rel(v.tables[i].rel));
            const From& f = from[i];
            const bool whole = f.columns.size() == f.kinds.size() && std::ranges::is_sorted(f.columns) && std::ranges::adjacent_find(f.columns) == f.columns.end();
            const bool filled = is.rels[rel].name == output || std::ranges::any_of(is.rules, [&](const ee::Rule& r) { return size_t(r.head.rel_id) == rel; });
            if (whole && !filled) {
                ids[rel] = f.relation;           // shared with who else reads it
                continue;
            }
            std::vector<Kind> kinds;
            for (const size_t c: f.columns) {
                kinds.push_back(f.kinds[c]);
            }
            LOGOS_TRY(ids[rel], own(p, is.rels[rel].name, kinds));
            LOGOS_TRY(auto rule, columns_of(f.kinds, f.columns));
            rule.head.rel_id = int(*ids[rel]);
            rule.body[0].atom.rel_id = int(f.relation);
            LOGOS_TRY_VOID(take(p, w, std::move(rule)));
        }
        for (size_t r = 0; r < is.rels.size(); r++) {
            if (!ids[r]) {
                std::vector<Kind> kinds;
                for (const auto& x: is.rels[r].attrs) {
                    kinds.push_back(x.kind);
                }
                LOGOS_TRY(ids[r], own(p, is.rels[r].name, kinds));
            }
        }
        for (auto& rule: is.rules) {
            each_atom(rule, [&](ee::Atom& x) { x.rel_id = int(*ids[size_t(x.rel_id)]); });
            LOGOS_TRY_VOID(take(p, w, std::move(rule)));
        }
        const auto out = size_t(is.find_rel(output));
        std::vector<SqlType> types;
        for (const auto& x: is.rels[out].attrs) {
            types.push_back(SqlType{datalog_column(x)});
        }
        RowsAt r{*ids[out], Layout::of(types, std::vector<bool>(types.size()))};
        r.layout.is_set();
        return r;
    }

    Expected<RowsAt> load_program(Storage& st, const Wanted& w, Loaded& p)
    {
        auto v = parse_datalog_view(w.is->text);
        if (!v) {
            return wrong(w, v.error());
        }
        if (v->tables.size() != w.is->reads.size()) {
            return sql_error("XX000", std::format("the incremental view \"{}\": a program of {} tables over {}", w.name, v->tables.size(), w.is->reads.size()));
        }
        std::vector<std::vector<TypeId>> types;
        for (size_t i = 0; i < w.is->reads.size(); i++) {
            const auto& r = w.is->reads[i];
            auto& of = types.emplace_back();
            const auto add = [&](TypeId t) { of.push_back(v->tables[i].columns.at(of.size()).tells() ? TypeId::boolean : t); };
            if (shape_.wanted.contains(r.rid)) {
                LOGOS_TRY_VOID(load(st, r.rid));
                const Loaded& view = programs_.at(r.rid);
                for (const int32_t a: r.attnums) {
                    add(view.layout.columns.at(size_t(a - 1)).type.id);
                }
                continue;
            }
            const auto table = st.catalog().table_of_rid(r.rid);
            for (const int32_t a: r.attnums) {
                const int at = table ? column_at(*table, int16_t(a)) : -1;
                add(at < 0 ? TypeId::unknown : table->cols[size_t(at)].type.id);
            }
        }
        if (const auto e = set_table_types(*v, types)) {
            return wrong(w, *e);
        }
        std::vector<From> from;
        for (size_t i = 0; i < v->tables.size(); i++) {
            const auto& r = w.is->reads[i];
            From f;
            std::vector<Kind> kinds;
            if (shape_.wanted.contains(r.rid)) {
                const Loaded& of = programs_.at(r.rid);
                for (const TypeId t: types[i]) {
                    kinds.push_back(datalog_kind(t).value_or(Kind::number));
                }
                p.programs.push_back(r.rid);
                // A column asked for its NULLs that has none: there are no rows.
                bool never = false, asked = false;
                for (size_t c = 0; c < r.attnums.size(); c++) {
                    asked = asked || v->tables[i].columns[c].null == Null::asked;
                    never = never || (v->tables[i].columns[c].null == Null::only && !of.layout.columns.at(size_t(r.attnums[c] - 1)).null);
                }
                if (of.is.is->plain && !never && !asked) {
                    f.relation = of.output;
                    f.kinds = of.layout.kinds;
                    for (const int32_t a: r.attnums) {
                        f.columns.push_back(size_t(a - 1));
                    }
                }
                else {
                    // SQL's rows are a bag, with NULLs.
                    std::vector<views::Taken> columns;
                    for (size_t c = 0; c < r.attnums.size(); c++) {
                        const auto& x = v->tables[i].columns[c];
                        columns.push_back({size_t(r.attnums[c] - 1), {}, {}, x.null == Null::only, x.null == Null::asked});
                        if (x.null == Null::value) {
                            columns.back().key = std::format("{}:{}", int(kinds[c]), x.value->text);
                            if (kinds[c] == Kind::symbol) {
                                columns.back().instead = [&symbols = circuit_->symbols(), text = x.value->text] { return symbols.intern(text); };
                            }
                            else {
                                columns.back().instead = [word = literal_word(kinds[c], *x.value)] { return word; };
                            }
                        }
                    }
                    LOGOS_TRY(f.relation, own(p, std::format("{} of {}", of.is.name, w.name), kinds));
                    f.kinds = kinds;
                    for (size_t c = 0; c < kinds.size(); c++) {
                        f.columns.push_back(c);
                    }
                    if (!never) {
                        LOGOS_TRY_VOID(take(p, w, views::taking({of.output, of.layout}, columns, f.relation, *scalars_)));
                    }
                }
            }
            else {
                LOGOS_TRY(auto key, base(st, r, v->tables[i], w));
                const Base& b = bases_.at(key);
                f.relation = b.relation;
                f.kinds = kinds = kinds_of(b);
                for (size_t c = 0; c < kinds.size(); c++) {
                    f.columns.push_back(c);
                }
                p.bases.push_back(std::move(key));
            }
            from.push_back(std::move(f));
        }
        return run_program(std::move(*v), from, w, p);
    }

    Expected<RowsAt> load_query(Storage& st, uint64_t oid, const Wanted& w, Loaded& p)
    {
        LOGOS_TRY(const auto q, views::Query::read(st, *w.query, views::Query::Of{w.name, st.catalog().owner_of(oid)}));
        views::Host host{
            .relation = [&](std::string name, const std::vector<Kind>& kinds) { return own(p, name, kinds); },
            .grouping = [&](const std::vector<Kind>& from, circuit::Grouping g) { return own(p, from, std::move(g)); },
            .rows = [&](uint64_t rid, std::span<const int> columns) -> Expected<RowsAt> {
                if (!shape_.wanted.contains(rid)) {
                    return table_rows(st, rid, columns, p);
                }
                LOGOS_TRY_VOID(load(st, rid));
                const Loaded& of = programs_.at(rid);
                p.programs.push_back(rid);
                RowsAt r{of.output, of.layout};
                r.layout.columns.clear();
                for (const int c: columns) {
                    r.layout.columns.push_back(of.layout.columns.at(size_t(c)));
                }
                return r;
            },
            .program = [&](const std::string& text, std::span<const RowsAt> tables, std::span<const SqlType>) -> Expected<RowsAt> {
                auto v = parse_datalog_view(text);
                if (!v) {
                    return wrong(w, v.error());
                }
                std::vector<std::vector<TypeId>> types;
                for (const RowsAt& t: tables) {
                    auto& of = types.emplace_back();
                    for (const auto& c: t.layout.columns) {
                        of.push_back(c.type.id);
                    }
                }
                if (const auto e = set_table_types(*v, types)) {
                    return wrong(w, *e);
                }
                std::vector<From> from;
                for (size_t i = 0; i < tables.size() && i < v->tables.size(); i++) {
                    From f{tables[i].relation, tables[i].layout.kinds, {}};
                    for (size_t c = 0; c < f.kinds.size(); c++) {
                        f.columns.push_back(c);
                    }
                    from.push_back(std::move(f));
                }
                return run_program(std::move(*v), from, w, p);
            },
            .rule = [&](ee::Rule rule) { return take(p, w, std::move(rule)); },
            .time = time_,
            .due = [&](size_t relation, views::Due due) { p.dues.emplace_back(relation, due.shift); },
            .scalars = *scalars_,
            .view = oid,
            .name = w.name,
        };
        return views::rules_of(*q, host);
    }

    Expected<void> load(Storage& st, uint64_t oid)
    {
        if (programs_.contains(oid)) {
            return {};
        }
        const Wanted& w = shape_.wanted.at(oid);
        Loaded p;
        p.is = w;
        p.key = key_of(oid, w);
        LOGOS_TRY(auto out, w.is->plain ? load_program(st, w, p) : load_query(st, oid, w, p));
        p.output = out.relation;
        p.layout = std::move(out.layout);
        if (w.kept) {
            LOGOS_TRY(p.ids, RowPlaces::make(p.width()));
            view_of_.emplace(p.output, oid);
        }
        programs_.emplace(oid, std::move(p));
        pending_ = true;                         // the rules
        return {};
    }

    // ---- The views' tables

    void move(uint64_t view, Loaded& v, std::span<const Word> row, int64_t rid, int sign)
    {
        moved_.push_back({view, rid, int8_t(sign), moved_cells_.size()});
        moved_cells_.insert(moved_cells_.end(), row.begin(), row.end());
        v.ids->change(row, rid, sign);
    }

    static std::string key_of(uint64_t oid, const Wanted& w)
    {
        std::string is = w.is->plain ? w.is->text : w.stamp;
        if (w.is->plain) {
            for (const auto& r: w.is->reads) {
                is += std::format(";{}", r.rid);
                for (const int32_t a: r.attnums) {
                    is += std::format(",{}", a);
                }
            }
        }
        return std::format("view {} {}", oid, name_of(is).to_string());
    }

    // A circuit without rules; `saved`: with the texts that the store has, and the numbers. false: it has them not.
    Expected<bool> make(Storage& st, bool saved)
    {
        circuit_ = std::make_unique<Circuit>(std::vector<circuit::Relation>{});
        if (saved) {
            LOGOS_TRY(const bool is, saved_.begin(st, *circuit_));
            if (!is) {
                return false;
            }
        }
        else if (st.keeps_view_state()) {
            circuit_->symbols().watch();
            circuit_->records().table().watch();
        }
        scalars_ = std::make_unique<Scalars>(*circuit_, [this](uint64_t view) {
            const auto w = shape_.wanted.find(view);
            return w == shape_.wanted.end() ? std::string() : w->second.name;
        });
        circuit_->set_poll([this](size_t rows) {
            polled_ += rows;
            return go_on(rows);
        });
        reconciled_ = true;
        return true;
    }

    // As the last commit left it, if the tables are what they were then: the rules, then the rows that the store has.
    Expected<bool> restore(Storage& st)
    {
        const int64_t before = time_;
        const auto unused = [&](std::string why) {
            const auto was = saved_.over().marks.find(TIME_MARK);
            time_ = was == saved_.over().marks.end() ? before : std::max(before, int64_t(was->second.lo));      // it does not go back
            fills_.unused = std::move(why);
            chill();
            return false;
        };
        LOGOS_TRY(auto none, saved_.open(st));
        if (none) {
            return unused(std::move(*none));
        }
        const auto name = [&](uint64_t t) { return "\"" + st.catalog().table_of_rid(t)->name + '"'; };
        std::set<uint64_t> tables;
        for (const auto& [oid, w]: shape_.wanted) {
            if (w.kept) {
                tables.insert(oid);
            }
        }
        for (const auto& [oid, leaves]: shape_.leaves) {
            tables.insert(leaves.begin(), leaves.end());
        }
        for (const uint64_t t: tables) {
            const auto was = saved_.over().marks.find(t);
            if (was == saved_.over().marks.end()) {
                return unused(std::format("it does not know the table {}", name(t)));
            }
            LOGOS_TRY(const auto is, st.rows_mark(t));
            if (is != was->second) {
                return unused(std::format("the table {} has other rows", name(t)));
            }
        }
        const auto time = saved_.over().marks.find(TIME_MARK);
        time_ = time == saved_.over().marks.end() ? TS_NOBEGIN : int64_t(time->second.lo);
        LOGOS_TRY(const bool made, make(st, true));
        if (!made) {
            return unused("its texts cannot be read");
        }
        {
            struct Restoring {
                bool& on;
                ~Restoring() { on = false; }
            } restoring{restoring_ = true};
            for (const auto& [oid, w]: shape_.wanted) {
                LOGOS_TRY_VOID(load(st, oid));
            }
        }
        index_uses();
        LOGOS_TRY_VOID(step(st, {}));
        for (const auto& [key, b]: bases_) {
            const auto was = saved_.over().leaves.find(key);
            if (was == saved_.over().leaves.end() || !std::ranges::equal(was->second, b.leaves, {}, {}, &Base::Leaf::table)) {
                return unused(std::format("the table {} has other partitions", name(b.table)));
            }
        }
        std::vector<std::pair<Name, flow::Arrangement*>> places;
        for (auto& [oid, p]: programs_) {
            if (p.ids) {
                places.emplace_back(places_name(p), &p.ids->rows());
            }
        }
        LOGOS_TRY(auto why, saved_.rows(st, *circuit_, places));
        if (why) {
            return unused(std::move(*why));
        }
        for (auto& [oid, p]: programs_) {
            if (p.ids) {
                p.ids->count();
                p.fresh = false;
            }
        }
        circuit_->set_history(true);
        if (st.catalog_changed()) {
            epoch_++;                            // as in fill()
        }
        saved_epoch_ = epoch_;
        made_time_ = time_;
        find_next();
        fills_.from_state++;
        fills_.unused.clear();
        LOGOS_TRY_VOID(measure(st.incremental_work_mem()));
        return true;
    }

    // Everything from the tables, then the views' rows compared with what they have; or from the store (`saved`).
    Expected<void> fill(Storage& st, bool saved = true, std::optional<int64_t> now = {})
    {
        const int64_t before = time_;
        const Runs runs(*this, st);
        if (saved && st.keeps_view_state()) {
            auto is = restore(st);
            if (!is) {
                time_ = before;
                chill();
                return Unexpected(std::move(is.error()));
            }
            if (*is) {
                return {};
            }
        }
        const auto all = [&]() -> Expected<void> {
            LOGOS_TRY_VOID(make(st, false));
            for (const auto& [oid, w]: shape_.wanted) {
                LOGOS_TRY_VOID(load(st, oid));
            }
            index_uses();
            LOGOS_TRY_VOID(step(st, now.value_or(view_clock())));
            circuit_->set_history(true);
            return write(st);
        };
        if (auto r = all(); !r) {
            chill();
            return r;
        }
        if (st.catalog_changed()) {
            epoch_++;                            // what it was filled for may be rolled back
        }
        made_time_ = time_;
        rewritten_.clear();
        fills_.from_tables++;
        return {};
    }

    // What the last step did to the outputs.
    Expected<void> write(Storage& st)
    {
        std::vector<std::pair<uint64_t, size_t>> views;
        circuit_->changed([&](size_t relation) {
            if (const auto v = view_of_.find(relation); v != view_of_.end()) {
                views.emplace_back(v->second, relation);
            }
        });
        for (auto& [oid, p]: programs_) {
            if (p.ids && p.fresh && std::ranges::find(views, oid, &std::pair<uint64_t, size_t>::first) == views.end()) {
                views.emplace_back(oid, p.output);       // no rows, and its table may have some
            }
        }
        const Runs runs(*this, st);
        struct Writing {
            bool& on;
            ~Writing() { on = false; }
        } writing{writing_ = true};
        for (const auto& [oid, relation]: views) {
            touched_.insert(oid);
            Loaded& v = programs_.at(oid);
            std::vector<Word> gone, come;
            circuit_->changes(relation, [&](std::span<const Word> row, int64_t by) { (by > 0 ? come : gone).insert_range((by > 0 ? come : gone).end(), row); });
            const auto t = st.catalog().table(rel_key_of(st, oid));
            if (!t) {
                return sql_error("XX000", std::format("the incremental view \"{}\" has no table", v.is.name));
            }
            LOGOS_TRY_VOID(v.fresh ? compare(st, *t, oid, v, come) : apply(st, *t, oid, v, gone, come));
        }
        return {};
    }

    static std::string rel_key_of(Storage& st, uint64_t oid)
    {
        const auto t = st.catalog().table_of_rid(oid);
        return t ? rel_key(t->schema, t->name) : std::string();
    }

    // A row that only came from elsewhere is in its place: it leaves both.
    Expected<void> settle_bag(uint64_t oid, Loaded& v, std::vector<Word>& gone, std::vector<Word>& come)
    {
        const size_t n = v.width(), shown = v.layout.shown;
        std::unordered_multimap<uint64_t, size_t> by_values;
        const auto hash = [&](const std::vector<Word>& rows, size_t at) { return RowIds::hash(std::span(rows).subspan(at, shown)); };
        for (size_t at = 0; at < gone.size(); at += n) {
            by_values.emplace(hash(gone, at), at);
        }
        std::vector<uint8_t> out(gone.size() / n);
        std::vector<Word> rest;
        for (size_t at = 0; at < come.size(); at += n) {
            const std::span<const Word> row = std::span(come).subspan(at, n);
            auto [from, to] = by_values.equal_range(hash(come, at));
            from = std::find_if(from, to, [&](const auto& g) { return std::ranges::equal(row.first(shown), std::span(gone).subspan(g.second, shown)); });
            if (from == to) {
                rest.append_range(row);
                continue;
            }
            const auto was = std::span<const Word>(gone).subspan(from->second, n);
            const auto rid = v.ids->find(was);
            if (!rid) {
                return sql_error("XX000", std::format("the incremental view \"{}\" has no row that is to go", v.is.name));
            }
            const int64_t is = *rid;
            move(oid, v, was, is, -1);
            move(oid, v, row, is, 1);
            out[from->second / n] = 1;
            by_values.erase(from);
        }
        come = std::move(rest);
        rest.clear();
        for (size_t i = 0; i < out.size(); i++) {
            if (!out[i]) {
                rest.append_range(std::span<const Word>(gone).subspan(i * n, n));
            }
        }
        gone = std::move(rest);
        return {};
    }

    Expected<void> apply(Storage& st, Table& t, uint64_t oid, Loaded& v, std::vector<Word> gone, std::vector<Word> all)
    {
        const size_t n = v.width();
        if (v.is_bag() && !gone.empty() && !all.empty()) {
            LOGOS_TRY_VOID(settle_bag(oid, v, gone, all));
        }
        const std::span<const Word> come = all;
        // A row that goes is written over by one that comes, in place: a group's count that is another costs an update. Not under an
        // index that looks at each entry by itself: a key may still be in a row that goes later.
        const size_t pairs = st.derived_unique_indexes(t).empty() ? std::min(gone.size(), come.size()) : 0;
        const std::span<const Word> rest = come.subspan(pairs);
        Row row, now;
        for (size_t at = 0, i = 0; at < gone.size(); at += n) {
            if (++i % LOOK == 0) {
                LOGOS_TRY_VOID(go_on(0));
            }
            const auto words = std::span<const Word>(gone).subspan(at, n);
            const auto rid = v.ids->find(words);
            if (!rid) {
                return sql_error("XX000", std::format("the incremental view \"{}\" has no row that is to go", v.is.name));
            }
            LOGOS_TRY_VOID(values_of(v, words, row));
            const int64_t from = *rid;
            if (at < pairs) {
                LOGOS_TRY_VOID(values_of(v, come.subspan(at, n), now));
                LOGOS_TRY(const int64_t to, st.update(t, from, now, row));
                move(oid, v, words, from, -1);
                move(oid, v, come.subspan(at, n), to, 1);
                continue;
            }
            LOGOS_TRY_VOID(st.remove(t, from, row));
            move(oid, v, words, from, -1);
        }
        if (!rest.empty()) {
            LOGOS_TRY(const int64_t first, st.next_rid(t));
            LOGOS_TRY_VOID(append(st, t, v, rest));
            for (size_t at = 0; at < rest.size(); at += n) {
                move(oid, v, rest.subspan(at, n), first + int64_t(at / n), 1);
            }
        }
        LOGOS_TRY_VOID(v.ids->settle([this] { return go_on(0); }));
        return keys_hold(st, t, v, come);
    }

    Expected<void> append(Storage& st, Table& t, const Loaded& v, std::span<const Word> rows)
    {
        const size_t n = v.width();
        std::optional<Error> bad;
        LOGOS_TRY_VOID(st.append_rows(t, rows.size() / n, [&](size_t i, Row& to) {
            if (auto r = values_of(v, rows.subspan(i * n, n), to); !r) {
                bad = std::move(r.error());
            }
        }));
        return bad ? Expected<void>(Unexpected(std::move(*bad))) : Expected<void>{};
    }

    // The view's unique indexes, once all its rows are written: SQL's statements look at the keys of the rows they write, and these rows are
    // the program's.
    Expected<void> keys_hold(Storage& st, const Table& t, const Loaded& v, std::span<const Word> come)
    {
        const size_t n = v.width();
        Row row, key;
        for (const UniqueKey& u: t.uniques) {
            for (size_t at = 0, i = 0; at < come.size(); at += n) {
                if (++i % LOOK == 0) {
                    LOGOS_TRY_VOID(go_on(0));
                }
                LOGOS_TRY_VOID(values_of(v, come.subspan(at, n), row));
                key.clear();
                std::string names, values;
                for (const int c: u.cols) {
                    key.push_back(row[size_t(c)]);
                }
                LOGOS_TRY(const auto rows, st.lookup(u.ctr, key));
                if (rows.size() < 2) {
                    continue;
                }
                for (size_t c = 0; c < u.cols.size(); c++) {
                    names += (c ? ", " : "") + t.cols[size_t(u.cols[c])].name;
                    values += (c ? ", " : "") + format(key[c]).value_or("null");
                }
                return about(sql_error_detail("23505", std::format("duplicate key value violates unique constraint \"{}\"", u.name),
                                              std::format("Key ({})=({}) would be in two rows of the incremental view \"{}\".", names, values, t.name)),
                             ErrorObject{st.catalog().schema_name(t.schema), t.name, {}, u.name, {}});
            }
        }
        return {};
    }

    // The first time: the table has the rows of before the store was closed, or none.
    Expected<void> compare(Storage& st, Table& t, uint64_t oid, Loaded& v, std::span<const Word> rows)
    {
        const size_t n = v.width(), shown = v.layout.shown;
        // Rows may be equal but for where they come from: the table's are given to them one by one.
        RowIds by_values(shown);                 // the first of those that have no RID yet, from 1 on
        std::vector<int64_t> next, rids(rows.size() / n);
        for (size_t i = 0; i < rids.size(); i++) {
            const auto values = rows.subspan(i * n, shown);
            const int64_t* const before = by_values.find(values);
            next.push_back(before ? *before : 0);
            by_values.put(values, int64_t(i) + 1);
        }
        std::vector<int64_t> gone;
        std::vector<Word> words;
        size_t i = 0;
        LOGOS_TRY_VOID(st.stream(t, [&](int64_t rid, RowRef row) -> Expected<bool> {
            if (++i % LOOK == 0) {
                LOGOS_TRY_VOID(go_on(0));
            }
            scalars_->cells().row(v.layout, words, [&](size_t c) -> const Value& { return row[c]; });
            int64_t* const one = by_values.find(std::span(words).first(shown));
            if (!one || !*one) {
                gone.push_back(rid);
                return true;
            }
            const auto at = size_t(*one - 1);
            *one = next[at];
            rids[at] = rid;
            return true;
        }));
        std::vector<Word> come;
        std::vector<size_t> come_at;
        for (size_t i = 0; i < rids.size(); i++) {
            if (rids[i] == 0) {
                come.append_range(rows.subspan(i * n, n));
                come_at.push_back(i);
            }
        }
        const auto places = [&] {
            for (size_t i = 0; i < rids.size(); i++) {
                v.ids->change(rows.subspan(i * n, n), rids[i], 1);
            }
            return v.ids->settle([this] { return go_on(0); });
        };
        v.fresh = false;
        if (gone.empty() && come.empty()) {
            return places();
        }
        epoch_++;                                // the circuit does not go back to what the table had
        for (size_t at = 0; at < gone.size(); at += LOOK) {
            LOGOS_TRY_VOID(go_on(0));
            std::vector<std::pair<int64_t, Row>> batch;
            TextPool texts;
            LOGOS_TRY_VOID(st.fetch(t, std::span(gone).subspan(at, std::min(LOOK, gone.size() - at)), [&](int64_t rid, RowRef row) -> Expected<bool> {
                batch.emplace_back(rid, Row(row.begin(), row.end()));
                own(batch.back().second, texts);
                return true;
            }));
            for (const auto& [rid, row]: batch) {
                LOGOS_TRY_VOID(st.remove(t, rid, row));
            }
        }
        if (come.empty()) {
            return places();
        }
        LOGOS_TRY(const int64_t first, st.next_rid(t));
        LOGOS_TRY_VOID(append(st, t, v, come));
        for (size_t i = 0; i < come_at.size(); i++) {
            rids[come_at[i]] = first + int64_t(i);
        }
        LOGOS_TRY_VOID(places());
        return keys_hold(st, t, v, come);
    }
};

// What CREATE says, with the places in the statement: the program is read as when it is loaded, into a circuit that is thrown away.
Expected<void> Keeper::check(Storage& st, const Table& view, QueryRef query)
{
    LOGOS_TRY(const auto q, l3::program_query(*view.mv_def));
    if (!q.plain) {
        LOGOS_TRY(const auto is, views::Query::read(st, query, {}));
        return {};
    }
    const auto refused = [&](const DatalogError& e) -> Unexpected {
        auto r = sql_error_detail_hint(e.code, e.what, "", e.hint);
        const RangeRef t = query.from()[0];
        if (!t.program_at()) {
            return r;
        }
        const std::string source = t.program_text();
        ee::Loc at = e.loc;
        if (source != q.text) {          // the binder completed it: a place of the whole text as one of the written one
            TextPool pool;
            std::vector<SqlType> none;
            const auto whole = Binder(st, pool, none).whole_program(source, nullptr, false, view.name);
            at = whole && *whole && (*whole)->text == q.text ? (*whole)->in_source(e).loc : ee::Loc{};
        }
        return Unexpected(with_position(std::move(r.error()), at.line ? Pos(place_in_statement(source, datalog_offset(source, at), t.program_at(), t.program_quote())) : t.pos()));
    };
    auto v = parse_datalog_view(q.text);
    if (!v) {
        return refused(v.error());
    }
    std::vector<std::vector<TypeId>> types;
    for (size_t i = 0; i < v->tables.size() && i < q.reads.size(); i++) {
        const auto& r = q.reads[i];
        auto& of_columns = types.emplace_back();
        const auto add = [&](TypeId t) { of_columns.push_back(v->tables[i].columns.at(of_columns.size()).tells() ? TypeId::boolean : t); };
        if (const auto t = st.catalog().table_of_rid(r.rid)) {
            for (const int32_t a: r.attnums) {
                const int at = column_at(*t, int16_t(a));
                add(at < 0 ? TypeId::unknown : t->cols[size_t(at)].type.id);
            }
        }
        else if (const View* x = view_of(st.catalog().cat(), r.rid)) {
            LOGOS_TRY(const auto of, l3::program_query(*x->def));
            if (!of.plain) {
                LOGOS_TRY(const auto is, views::Query::read(st, *x->query, views::Query::Of{x->name, st.catalog().owner_of(x->oid)}));
                LOGOS_TRY(const auto shape, view_table(st, rel_key(x->schema, x->name)));
                for (const int32_t a: r.attnums) {
                    add(shape->cols.at(size_t(a - 1)).type.id);
                }
                continue;
            }
            const auto is = parse_datalog_view(of.text);
            if (!is) {
                return refused(is.error());
            }
            for (const int32_t a: r.attnums) {
                add(datalog_column(is->program.rels[size_t(is->output)].attrs.at(size_t(a - 1))));
            }
        }
        else {
            return not_kept(view.name, v->tables[i].name, "a relation of the system");
        }
    }
    if (const auto e = set_table_types(*v, types)) {
        return refused(*e);
    }
    auto a = ee::analyse(std::move(v->program));
    if (!a) {
        return refused(datalog_error(a.error()));
    }
    const auto unsupported = [&](ee::Loc loc, std::string what) {
        return refused({loc, std::move(what), "0A000", "Without incremental = true the view is filled by REFRESH MATERIALIZED VIEW."});
    };
    std::vector<circuit::Relation> relations;
    for (const auto& r: a->program.rels) {
        if (!r.choice.empty()) {
            return unsupported(r.loc, std::format("relation \"{}\" has a choice-domain: which rows it has depends on the order they come in, and an incremental view has none", r.name));
        }
        circuit::Relation is{r.name, {}};
        for (const auto& x: r.attrs) {
            is.kinds.push_back(x.kind);
        }
        relations.push_back(std::move(is));
    }
    Circuit c(std::move(relations));
    for (const auto& r: a->program.rules) {
        const ee::Expr* ord = calls(r.body, "ord");
        for (size_t i = 0; !ord && i < r.head.args.size(); i++) {
            ord = calls(*r.head.args[i], "ord");
        }
        if (ord) {
            return unsupported(ord->loc, "ord() is a number that a symbol has while the program runs: an incremental view cannot keep it");
        }
        if (const auto took = c.change_rule(r, 1); !took) {
            const DatalogError e = datalog_error(took.error());
            return unsupported(e.loc, e.what);
        }
    }
    return {};
}

}

const ViewKeeping circuit_keeping{
    .make = []() -> std::unique_ptr<ViewKeeper> { return std::make_unique<Keeper>(); },
    .check = &Keeper::check,
};

}
