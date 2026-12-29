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

// What keeps the incremental views (docs/sql-datalog-views-design.md, 5 and 12), as the store
// sees it: it is told of each row that changes and writes the views' tables at a statement's
// end. It is a branch's, and who holds the branch's writer calls it. The one there is stands
// above this module (lib/views).

#pragma once

#include "storage.hpp"

#include <cstdint>
#include <memory>
#include <span>
#include <string_view>

namespace memoria::sql {

class ViewKeeper {
public:
    // A place in the transaction to go back to: a savepoint.
    struct Mark {
        uint64_t epoch{};
        size_t steps{}, rids{}, relocated{};
        int64_t time{};                          // the views'
    };
    // A row that ROLLBACK TO brought back: it was at `from`.
    struct Relocated {
        uint64_t table{};
        int64_t from{}, to{};
    };

    virtual ~ViewKeeper() = default;

    // A row of `t` is about to change.
    virtual Expected<void> before(Storage& st, const Table& t) = 0;
    // It did: from `old` at `rid` (null: a new row) to `row` at `now` (null: it is gone).
    virtual Expected<void> changed(Storage& st, const Table& t, const Row* old, int64_t rid, const Row* row, int64_t now) = 0;
    // A statement's end: the views follow their tables. `fill`: also those that nothing has been
    // computed for since the store was opened; `anew`: all from their tables, whatever they have;
    // `due`: no statement's, rows come and go by the time alone. `now`: the time (a timestamptz)
    // of a step that is made (docs/sql-views-time-design.md); none: the clock's.
    using Fill = Storage::ViewFill;
    virtual Expected<void> settle(Storage& st, Fill fill, std::optional<int64_t> now) = 0;
    // Whether a `settle` for the time alone may have something to do, and when the next one will have,
    // as far as is known. The writer need not be held.
    virtual bool due(int64_t now) const noexcept = 0;
    virtual std::optional<int64_t> next_due() const noexcept = 0;
    // Whether there is something that the store does not have.
    virtual bool unsaved() const noexcept = 0;
    // After the last `settle` of a transaction that is to be committed: what is kept of all this in the store goes with it.
    virtual Expected<void> keep(Storage& st) = 0;
    virtual std::optional<Storage::ViewCircuit> circuit() const = 0;
    // The rows of a view it keeps.
    virtual size_t rows(uint64_t view) const = 0;

    // Whether changes of `t` are to be told at all.
    virtual Expected<bool> watches_now(Storage& st, const Table& t) = 0;
    // The same; an error is `before`'s to tell.
    bool watches(Storage& st, const Table& t)
    {
        const auto r = watches_now(st, t);
        return !r || *r;
    }

    virtual Mark mark() const = 0;
    virtual Mark start() const = 0;              // the transaction's
    // To the mark, the store's rows being as they were then; but `rows`, in the order they came back in, are elsewhere.
    virtual void back(Storage& st, const Mark& m, std::span<const Relocated> rows) noexcept = 0;
    // DDL made of the table, its rows not told of: it was written anew, and the rows have other RIDs; or other values;
    // or its columns have other attnums.
    enum class Rewritten: uint8_t { rids, values, numbers };
    virtual void rewritten(uint64_t table, Rewritten what) noexcept = 0;
    // The transaction's end, the writer still held.
    virtual void finish(bool committed) noexcept = 0;
};

// Who is told of each row that a session's statements change, before the views' keeper is: a run of
// Reeve that says what it changed (docs/reeve-design.md, 11.3). Not of a temporary table's, nor
// of rows written anew by DDL.
class ChangeListener {
public:
    virtual ~ChangeListener() = default;
    virtual void changed(const Storage& st, const Table& t, const Row* old, int64_t rid, const Row* row, int64_t now) = 0;
    // Whether it says which keys the rows of the clustered table have; then `key`, that of a row about to be written, new or in place of
    // `rid`: one that no other row has.
    virtual bool keys(const Table&) const noexcept { return false; }
    virtual Expected<int64_t> key(Storage& st, const Table& t, const Row& row, std::optional<int64_t> rid)
    {
        (void)st, (void)rid;
        return row[size_t(t.cluster)].i;
    }
    // A place to go back to, as a savepoint's; and what came after it undone.
    virtual size_t mark() const noexcept = 0;
    virtual void back(size_t mark) noexcept = 0;
    // The transaction ended, another may follow.
    virtual void finish(bool committed) noexcept = 0;
};

// Who makes one (set by the session's module), and what a view that is to be kept may not have:
// `query` is its query in the statement, for the places of errors.
struct ViewKeeping {
    std::unique_ptr<ViewKeeper> (*make)();
    Expected<void> (*check)(Storage& st, const Table& view, QueryRef query);
};
void set_view_keeping(const ViewKeeping* keeping) noexcept;
const ViewKeeping* view_keeping() noexcept;

// The time that a statement's step has: the machine's clock, a timestamptz. Tests set another one; null: the machine's.
void set_view_clock(int64_t (*clock)()) noexcept;
int64_t view_clock();

}
